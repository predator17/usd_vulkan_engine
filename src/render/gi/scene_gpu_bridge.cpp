#include "render/gi/scene_gpu_bridge.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/constants.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <unordered_map>

namespace usd_vk {

namespace {

OpenPBRParams convertUsdMaterialToOpenPBR(const UsdMaterialData& src) {
    OpenPBRParams p{};
    p.baseWeight           = src.baseWeight;
    p.baseColor            = src.baseColor;
    p.baseDiffuseRoughness = src.baseDiffuseRoughness;
    p.baseMetalness        = src.baseMetalness;

    p.specularWeight     = src.specularWeight;
    p.specularColor      = src.specularColor;
    p.specularRoughness  = src.specularRoughness;
    p.specularIOR        = src.specularIOR;
    p.specularAnisotropy = src.specularAnisotropy;

    p.transmissionWeight            = src.transmissionWeight;
    p.transmissionColor             = src.transmissionColor;
    p.transmissionDepth             = src.transmissionDepth;
    p.transmissionScatter           = src.transmissionScatter;
    p.transmissionScatterAnisotropy = src.transmissionScatterAnisotropy;
    p.transmissionDispersionScale   = src.transmissionDispersionScale;
    p.transmissionDispersionAbbe    = src.transmissionDispersionAbbeNumber;

    p.subsurfaceWeight            = src.subsurfaceWeight;
    p.subsurfaceColor             = src.subsurfaceColor;
    p.subsurfaceRadius            = src.subsurfaceRadius;
    p.subsurfaceRadiusScale       = src.subsurfaceRadiusScale;
    p.subsurfaceScatterAnisotropy = src.subsurfaceScatterAnisotropy;

    p.coatWeight     = src.coatWeight;
    p.coatColor      = src.coatColor;
    p.coatRoughness  = src.coatRoughness;
    p.coatAnisotropy = src.coatRoughnessAnisotropy;
    p.coatIOR        = src.coatIOR;
    p.coatDarkening  = src.coatDarkening;

    p.fuzzWeight    = src.fuzzWeight;
    p.fuzzColor     = src.fuzzColor;
    p.fuzzRoughness = src.fuzzRoughness;

    p.thinFilmWeight    = src.thinFilmWeight;
    p.thinFilmThickness = src.thinFilmThickness;
    p.thinFilmIOR       = src.thinFilmIOR;

    // Unify radiometric units: OpenPBR emissionLuminance is in physical nits (100 nits = 1.0 scene radiance),
    // while UsdPreviewSurface emissiveColor is already in scene radiance units -> convert to nits (* 100.0).
    p.emissionColor = src.emissionColor;
    p.emissionLuminance = (src.sourceType == UsdMaterialSourceType::UsdPreviewSurface)
                              ? (src.emissionLuminance * 100.0f)
                              : src.emissionLuminance;

    p.opacity    = src.geometryOpacity;
    p.thinWalled = src.geometryThinWalled;

    p.baseColorTex     = src.baseColorTexture;
    p.metallicTex      = src.metallicTexture;
    p.roughnessTex     = src.roughnessTexture;
    p.normalTex        = src.normalTexture;
    p.emissionTex      = src.emissionTexture;
    p.coatRoughnessTex = src.coatRoughnessTexture;
    p.transmissionTex  = src.transmissionTexture;
    p.opacityTex       = src.opacityTexture;

    p.mtlxFilePath       = src.mtlxFilePath;
    p.mtlxMaterialName   = src.mtlxMaterialName;
    p.hasProceduralGraph = src.hasProceduralGraph;

    switch (src.sourceType) {
        case UsdMaterialSourceType::MaterialXFile:
            p.sourceKind = MaterialSourceKind::MaterialXGraph;
            break;
        case UsdMaterialSourceType::UsdPreviewSurface:
            p.sourceKind = MaterialSourceKind::UsdPreviewSurface;
            break;
        default:
            p.sourceKind = src.hasProceduralGraph ? MaterialSourceKind::MaterialXGraph
                                                  : MaterialSourceKind::OpenPBR;
            break;
    }

    return p;
}

template <typename T>
bool uploadStorageBuffer(VulkanContext& context, VulkanBuffer& buf, const std::vector<T>& items) {
    const vk::DeviceSize bytes = std::max<vk::DeviceSize>(
        sizeof(T) * std::max<size_t>(items.size(), 1u), 64u);

    if (!buf.isInitialized() || buf.getSize() < bytes) {
        buf.cleanup(context);
        if (!buf.createVma(
                context,
                bytes,
                vk::BufferUsageFlagBits::eStorageBuffer |
                    vk::BufferUsageFlagBits::eTransferDst,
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
    vs.emissionTint     = glm::max(vol.emissionColor, glm::vec3(0.0f));
    vs.densityScale     = std::max(vol.densityScale, 0.0f);
    vs.emissionScale    = std::max(vol.emissionIntensity, 0.0f);
    vs.absorptionScale  = std::max(vol.absorptionScale, 0.0f);
    vs.extinctionScale  = 1.0f;
    vs.anisotropyG      = std::clamp(vol.anisotropy, -0.95f, 0.95f);
    vs.jitterStrength   = 1.0f;
    vs.stepCount        = 48u;
    return vs;
}

} // namespace

SceneGpuBridge::~SceneGpuBridge() = default;

bool SceneGpuBridge::initialize(VulkanContext& context, bool enableRT) {
    if (m_initialized) {
        return true;
    }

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

    if (!m_gpuSkinner.initialize(context, 128u)) {
        SPDLOG_WARN("SceneGpuBridge: Failed to initialize GpuSkinner; GPU skinning unavailable");
    }

    if (!uploadDummyBuffers(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to create initial GPU scene buffers");
        cleanup(context);
        return false;
    }

    m_forceFullRebuild = true;
    m_initialized      = true;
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

    m_materialCache.cleanup(context);
    m_textureManager.cleanup(context);

    m_drawCommands.clear();
    m_materialGBufferShaders.clear();
    m_lastScenePtr             = nullptr;
    m_lastGeometryRevision     = UINT64_MAX;
    m_lastTransformRevision    = UINT64_MAX;
    m_materialCount            = 0;
    m_lightCount               = 0;
    m_instanceCount            = 0;
    m_pendingGpuSkinning       = false;
    m_lastEffectiveGpuSkinning = false;
    m_initialized              = false;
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
        m_forceFullRebuild   = true;
    }
}

void SceneGpuBridge::setMaterialXLiveShadersEnabled(bool enabled) {
    if (m_materialXLiveShadersEnabled != enabled) {
        m_materialXLiveShadersEnabled = enabled;
        m_materialXLiveShadersDirty   = true;
    }
}

bool SceneGpuBridge::hasLiveMaterialXShader(uint32_t materialIndex) const {
    if (!m_materialXLiveShadersEnabled || materialIndex >= m_materialGBufferShaders.size()) {
        return false;
    }
    return m_materialGBufferShaders[materialIndex].hasValidSpirv();
}

vk::Pipeline SceneGpuBridge::getMaterialGBufferPipeline(VulkanContext& context,
                                                        uint32_t materialIndex,
                                                        vk::RenderPass renderPass,
                                                        vk::PipelineLayout pipelineLayout) {
    if (!m_materialXLiveShadersEnabled || materialIndex >= m_materialGBufferShaders.size()) {
        return vk::Pipeline();
    }
    const auto& entry = m_materialGBufferShaders[materialIndex];
    if (!entry.hasValidSpirv()) {
        return vk::Pipeline();
    }
    return m_materialCache.getOrCreateGBufferPipeline(
        context, renderPass, pipelineLayout, entry.contentHash, entry.vertSpirv, entry.fragSpirv);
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

void SceneGpuBridge::recordGpuSkinningAndRefit(vk::CommandBuffer cmd) {
    if (!m_initialized || !cmd || !m_gpuSkinner.isInitialized() || m_gpuSkinner.getRegisteredMeshCount() == 0u) {
        return;
    }

    m_gpuSkinner.recordSkinning(cmd);

    const std::vector<uint32_t> skinnedIds = m_gpuSkinner.getRegisteredPrototypeIds();

    if (m_accelStructures.isRayTracingActive()) {
        for (uint32_t protoId : skinnedIds) {
            if (m_accelStructures.isPrototypeDynamic(protoId)) {
                m_accelStructures.refitPrototypeBLAS(cmd, protoId);
            }
        }
    }

    // Mirror freshly skinned prototype vertices into the unified vertex buffer for GPU indirect multi-draw
    if (hasMergedGeometry()) {
        bool copiedAny = false;
        for (uint32_t protoId : skinnedIds) {
            if (protoId >= m_prototypes.size() || !m_prototypes[protoId].valid) {
                continue;
            }
            const auto& proto = m_prototypes[protoId];
            if (proto.vertexCount == 0u) {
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
            barrier.setDstAccessMask(vk::AccessFlagBits::eVertexAttributeRead);
            cmd.pipelineBarrier(
                vk::PipelineStageFlagBits::eTransfer,
                vk::PipelineStageFlagBits::eVertexInput,
                {}, 1u, &barrier, 0u, nullptr, 0u, nullptr);
        }
    }

    m_pendingGpuSkinning = false;
}

void SceneGpuBridge::recordVolumetrics(vk::CommandBuffer cmd,
                                       vk::ImageView hdrStorageView,
                                       vk::ImageView depthView,
                                       const glm::mat4& invViewProj,
                                       const glm::vec3& cameraPos,
                                       uint32_t width,
                                       uint32_t height,
                                       uint32_t frameIndex) {
    if (!m_initialized || !cmd || m_volumes.empty()) {
        return;
    }

    for (auto& entry : m_volumes) {
        if (!entry.visible || !entry.pass || !entry.pass->hasVolumeData()) {
            continue;
        }
        entry.pass->recordRaymarch(
            cmd,
            hdrStorageView,
            depthView,
            invViewProj,
            cameraPos,
            m_primaryLightToDir,
            m_primaryLightColor,
            width,
            height,
            frameIndex);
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
        ci.aabbMin       = dc.worldBoundsMin;
        ci.aabbMax       = dc.worldBoundsMax;
        ci.indexCount    = dc.indexCount;
        ci.firstIndex    = proto.mergedIndexOffset + dc.indexOffset;
        ci.vertexOffset  = static_cast<int32_t>(proto.mergedVertexOffset);
        ci.instanceIndex = dc.subMeshRefIndex;
        ci.instanceCount = 1u;
        ci.flags         = (!dc.hasValidBounds || dc.isSkinned) ? kCullFlagAlwaysVisible : 0u;
        out.push_back(ci);
    }
    return out;
}

bool SceneGpuBridge::uploadDummyBuffers(VulkanContext& context) {
    OpenPBRParams defMat{};
    std::vector<GpuOpenPBRMaterial> mats = {packGpuOpenPBRMaterial(defMat)};
    std::vector<GpuLight> lights(1);
    std::vector<GpuInstanceData> insts(1);
    std::vector<GpuSubMeshRef> refs(1);

    return uploadStorageBuffer(context, m_materialBuffer, mats) &&
           uploadStorageBuffer(context, m_lightBuffer, lights) &&
           uploadStorageBuffer(context, m_instanceBuffer, insts) &&
           uploadStorageBuffer(context, m_subMeshRefBuffer, refs);
}

void SceneGpuBridge::destroyPrototypes(VulkanContext& context) {
    for (auto& proto : m_prototypes) {
        proto.vertexBuffer.cleanup(context);
        proto.indexBuffer.cleanup(context);
        proto.vertexBDA          = 0;
        proto.indexBDA           = 0;
        proto.mergedVertexOffset = 0;
        proto.mergedIndexOffset  = 0;
        proto.valid              = false;
    }
    m_prototypes.clear();

    m_mergedVertexBuffer.cleanup(context);
    m_mergedIndexBuffer.cleanup(context);
    m_mergedVertexCount = 0;
    m_mergedIndexCount  = 0;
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
    const glm::vec3 bMin   = scene.getMinBounds();
    const glm::vec3 bMax   = scene.getMaxBounds();
    const glm::vec3 rawExt = glm::max(bMax - bMin, glm::vec3(1e-4f));
    m_sceneCenter          = 0.5f * (bMin + bMax);

    const float rawSpan = std::max({rawExt.x, rawExt.y, rawExt.z});
    m_sceneExtent       = rawSpan;

    // Keep cellSize <= 0.075m for standard scenes up to ~30m (strictly < 0.10m thin-wall partition),
    // while scaling cleanly for miniature (millimeter-scale) and large (>32m) scenes.
    if (rawSpan < 0.5f) {
        m_surfaceCacheCellSize = std::max(rawSpan / 64.0f, 1e-5f);
    } else if (rawSpan <= 32.0f) {
        m_surfaceCacheCellSize = std::clamp(rawSpan / 220.0f, 0.05f, 0.075f);
    } else {
        m_surfaceCacheCellSize = rawSpan / 440.0f;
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
        MaterialCompiledArtifact artifact =
            m_mtlxCompiler.compileGBufferShader(entry.mtlxPath, entry.mtlxMatName);
        if (artifact.hasValidSpirv()) {
            entry.contentHash = artifact.contentHash;
            entry.vertSpirv   = std::move(artifact.vertexSpirv);
            entry.fragSpirv   = std::move(artifact.fragmentSpirv);
            SPDLOG_INFO("SceneGpuBridge: Compiled live MaterialX G-Buffer shader '{}' (hash={})",
                        entry.mtlxMatName, artifact.contentHashHex);
        } else {
            SPDLOG_WARN("SceneGpuBridge: Live MaterialX G-Buffer compile failed for '{}': {} (falling back to baked maps)",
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
            destroyVolumes(context);
            m_gpuSkinner.clearMeshes(context);
            m_accelStructures.destroyTLAS(context);
            m_accelStructures.destroyAllBLAS(context);
            destroyPrototypes(context);
            m_drawCommands.clear();
            m_materialGBufferShaders.clear();
            m_instanceCount            = 0;
            m_lightCount               = 0;
            m_pendingGpuSkinning       = false;
            m_lastScenePtr             = nullptr;
            m_lastGeometryRevision     = UINT64_MAX;
            m_lastTransformRevision    = UINT64_MAX;
            flags.geometryRebuilt      = true;
            flags.descriptorsDirty     = true;
            flags.cullInstancesDirty   = true;
            flags.clearSurfaceCache    = true;
            flags.resetHistory         = true;
        }
        return flags;
    }

    const bool effectiveGpuSkinning = m_gpuSkinningEnabled || scene->isGpuSkinningEnabled();
    if (effectiveGpuSkinning != m_lastEffectiveGpuSkinning) {
        m_forceFullRebuild = true;
    }

    const uint64_t geomRev   = scene->getGeometryRevision();
    const uint64_t xfRev     = scene->getTransformRevision();
    const bool sceneChanged  = (scene != m_lastScenePtr) || m_forceFullRebuild;
    const bool geomDirty     = sceneChanged || (geomRev != m_lastGeometryRevision);
    const bool xfDirty       = geomDirty || (xfRev != m_lastTransformRevision);
    const bool mtlxModeDirty = m_materialXLiveShadersDirty;

    if (!geomDirty && !xfDirty && !mtlxModeDirty) {
        return flags;
    }

    context.waitIdle();
    updateSceneBoundsMetrics(*scene);

    if (geomDirty) {
        if (!rebuildMaterials(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU materials");
        }
        if (!rebuildPrototypesAndBLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU prototypes/BLAS");
        }
        if (!rebuildVolumes(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU volumes");
        }
        flags.geometryRebuilt    = true;
        flags.descriptorsDirty   = true;
        flags.cullInstancesDirty = true;
        flags.clearSurfaceCache  = true;
        flags.resetHistory       = true;
    }

    if (m_materialXLiveShadersEnabled && (geomDirty || mtlxModeDirty)) {
        ensureMaterialXLiveShadersCompiled();
    }
    if (mtlxModeDirty) {
        m_materialXLiveShadersDirty = false;
        flags.cullInstancesDirty    = true;
        flags.resetHistory          = true;
    }

    if (xfDirty) {
        if (!rebuildLights(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU lights");
        }
        if (!rebuildInstancesAndTLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU instances/TLAS");
        }
        if (!geomDirty) {
            updateVolumeTransforms(*scene);
        }

        // Upload animated skinning palettes when GPU compute skinning is active
        if (effectiveGpuSkinning && m_gpuSkinner.isInitialized() && m_gpuSkinner.getRegisteredMeshCount() > 0u) {
            bool anyUploaded = false;
            for (const auto& sm : scene->getGpuSkinnedMeshes()) {
                if (sm.prototypeId < 0) {
                    continue;
                }
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (m_gpuSkinner.hasSkinnedMesh(pid) && !sm.skinningMatrices.empty()) {
                    if (m_gpuSkinner.uploadJointMatrices(context, pid, sm.skinningMatrices)) {
                        anyUploaded = true;
                    }
                }
            }
            if (anyUploaded) {
                m_pendingGpuSkinning = true;
            }
        }

        flags.transformsUpdated  = true;
        flags.descriptorsDirty   = true;
        flags.cullInstancesDirty = true;
    }

    m_lastScenePtr             = scene;
    m_lastGeometryRevision     = geomRev;
    m_lastTransformRevision    = xfRev;
    m_lastEffectiveGpuSkinning = effectiveGpuSkinning;
    m_forceFullRebuild         = false;
    return flags;
}

bool SceneGpuBridge::bakeProceduralMaterialX(VulkanContext& context,
                                             const std::string& mtlxPath,
                                             const std::string& mtlxMatName,
                                             OpenPBRParams& inOutParams,
                                             OpenPBRTextureSlots& inOutSlots) {
    if (mtlxPath.empty() || !m_mtlxCompiler.isInitialized()) {
        return false;
    }

    constexpr uint32_t kBakeRes = 256u;
    const BakedProceduralMaps baked = m_mtlxCompiler.bakeProceduralMaps(mtlxPath, mtlxMatName, kBakeRes);
    if (!baked.valid || baked.resolution == 0u) {
        if (!baked.errorMessage.empty()) {
            SPDLOG_WARN("SceneGpuBridge: Failed to bake MaterialX graph '{}' from '{}': {}",
                        mtlxMatName, mtlxPath, baked.errorMessage);
        }
        return false;
    }

    if (baked.hasBaseColor && !baked.baseColorRgbaFloat.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace      = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName       = "mtlx_bake_albedo_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBAFloat(
            context, baked.resolution, baked.resolution, baked.baseColorRgbaFloat.data(), tp);
        if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
            inOutSlots.baseColorTex = static_cast<int32_t>(slot);
            inOutParams.baseColor   = glm::vec3(1.0f);
        }
    }
    if (baked.hasMetalness && !baked.metalnessRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace      = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName       = "mtlx_bake_metal_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(
            context, baked.resolution, baked.resolution, baked.metalnessRgba8.data(), tp);
        if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
            inOutSlots.metallicTex    = static_cast<int32_t>(slot);
            inOutParams.baseMetalness = 1.0f;
        }
    }
    if (baked.hasRoughness && !baked.roughnessRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace      = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName       = "mtlx_bake_rough_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(
            context, baked.resolution, baked.resolution, baked.roughnessRgba8.data(), tp);
        if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
            inOutSlots.roughnessTex       = static_cast<int32_t>(slot);
            inOutParams.specularRoughness = 1.0f;
        }
    }
    if (baked.hasNormal && !baked.normalRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace      = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName       = "mtlx_bake_normal_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(
            context, baked.resolution, baked.resolution, baked.normalRgba8.data(), tp);
        if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
            inOutSlots.normalTex = static_cast<int32_t>(slot);
        }
    }
    if (baked.hasFuzzWeight) {
        inOutParams.fuzzWeight = baked.averageFuzzWeight;
    }

    SPDLOG_INFO("SceneGpuBridge: Baked MaterialX procedural graph '{}' ({}x{}, albedo={}, metal={}, rough={}, normal={})",
                mtlxMatName, baked.resolution, baked.resolution,
                inOutSlots.baseColorTex, inOutSlots.metallicTex,
                inOutSlots.roughnessTex, inOutSlots.normalTex);
    return true;
}

bool SceneGpuBridge::rebuildMaterials(VulkanContext& context, const Scene& scene) {
    const auto& usdMaterials = scene.getMaterials();
    std::vector<GpuOpenPBRMaterial> gpuMaterials;
    gpuMaterials.reserve(usdMaterials.size() + 1u);

    m_materialGBufferShaders.clear();
    m_materialGBufferShaders.resize(usdMaterials.size() + 1u);
    m_proceduralMaterialCount = 0;

    auto loadTexSlot = [&](const std::string& path, TextureColorSpace cs) -> int32_t {
        if (path.empty()) {
            return kUnboundTextureSlot;
        }
        TextureCreateParams tp{};
        tp.colorSpace      = cs;
        tp.generateMipmaps = true;
        tp.flipVertically  = true; // OpenUSD UsdUVTexture uses bottom-left (0,0) UV origin
        uint32_t slot = TextureManager::kInvalidSlot;
        if (const auto* mem = scene.findEmbeddedAsset(path)) {
            slot = m_textureManager.loadTextureFromMemory(
                context, path, mem->data(), mem->size(), tp);
        } else {
            slot = m_textureManager.loadTexture(context, path, tp);
        }
        if (slot == TextureManager::kInvalidSlot || slot >= kMaxBindlessTextures) {
            return kUnboundTextureSlot;
        }
        return static_cast<int32_t>(slot);
    };

    for (size_t i = 0; i < usdMaterials.size(); ++i) {
        const UsdMaterialData& usdMat = usdMaterials[i];
        OpenPBRParams params = convertUsdMaterialToOpenPBR(usdMat);
        OpenPBRTextureSlots slots{};
        uint32_t shaderPipelineId = 0u;

        if (!usdMat.mtlxFilePath.empty() && m_mtlxCompiler.isInitialized()) {
            const std::string matName = !usdMat.mtlxMaterialName.empty()
                                            ? usdMat.mtlxMaterialName
                                            : usdMat.name;
            OpenPBRParams mtlxParams{};
            if (m_mtlxCompiler.extractOpenPBRParams(usdMat.mtlxFilePath, matName, mtlxParams)) {
                params = mtlxParams;
                params.mtlxFilePath     = usdMat.mtlxFilePath;
                params.mtlxMaterialName = matName;
                if (usdMat.hasProceduralGraph) {
                    params.hasProceduralGraph = true;
                }
            }

            if (const CachedMaterialShaders* cached = m_materialCache.getOrCompileFromFile(
                    context, m_mtlxCompiler, usdMat.mtlxFilePath, matName)) {
                shaderPipelineId = static_cast<uint32_t>(cached->contentHash & 0xFFFFFFFFu);
            }

            if (params.hasProceduralGraph || usdMat.hasProceduralGraph) {
                auto& gbufEntry              = m_materialGBufferShaders[i];
                gbufEntry.mtlxPath           = usdMat.mtlxFilePath;
                gbufEntry.mtlxMatName        = matName;
                gbufEntry.hasProceduralGraph = true;

                if (bakeProceduralMaterialX(context, usdMat.mtlxFilePath, matName, params, slots)) {
                    ++m_proceduralMaterialCount;
                    params.hasProceduralGraph = true;
                    params.sourceKind         = MaterialSourceKind::MaterialXGraph;
                }
            }
        }

        if (slots.baseColorTex == kUnboundTextureSlot && !params.baseColorTex.empty()) {
            slots.baseColorTex = loadTexSlot(params.baseColorTex, TextureColorSpace::SRGB);
        }
        if (slots.metallicTex == kUnboundTextureSlot && !params.metallicTex.empty()) {
            slots.metallicTex = loadTexSlot(params.metallicTex, TextureColorSpace::Linear);
        }
        if (slots.roughnessTex == kUnboundTextureSlot && !params.roughnessTex.empty()) {
            slots.roughnessTex = loadTexSlot(params.roughnessTex, TextureColorSpace::Linear);
        }
        if (slots.normalTex == kUnboundTextureSlot && !params.normalTex.empty()) {
            slots.normalTex = loadTexSlot(params.normalTex, TextureColorSpace::Linear);
        }
        if (slots.emissionTex == kUnboundTextureSlot && !params.emissionTex.empty()) {
            slots.emissionTex = loadTexSlot(params.emissionTex, TextureColorSpace::SRGB);
        }
        if (slots.coatRoughnessTex == kUnboundTextureSlot && !params.coatRoughnessTex.empty()) {
            slots.coatRoughnessTex = loadTexSlot(params.coatRoughnessTex, TextureColorSpace::Linear);
        }
        if (slots.transmissionTex == kUnboundTextureSlot && !params.transmissionTex.empty()) {
            slots.transmissionTex = loadTexSlot(params.transmissionTex, TextureColorSpace::Linear);
        }
        if (slots.opacityTex == kUnboundTextureSlot && !params.opacityTex.empty()) {
            slots.opacityTex = loadTexSlot(params.opacityTex, TextureColorSpace::Linear);
        }

        gpuMaterials.push_back(packGpuOpenPBRMaterial(
            params, slots, shaderPipelineId, static_cast<uint32_t>(i)));
    }

    m_defaultMaterialIndex = static_cast<uint32_t>(gpuMaterials.size());
    OpenPBRParams fallbackMat{};
    fallbackMat.baseColor         = glm::vec3(0.72f, 0.72f, 0.74f);
    fallbackMat.specularRoughness = 0.45f;
    gpuMaterials.push_back(packGpuOpenPBRMaterial(fallbackMat, {}, 0u, m_defaultMaterialIndex));

    m_materialCount = static_cast<uint32_t>(gpuMaterials.size());
    return uploadStorageBuffer(context, m_materialBuffer, gpuMaterials);
}

bool SceneGpuBridge::rebuildLights(VulkanContext& context, const Scene& scene) {
    const auto& sceneLights = scene.getLights();
    std::vector<GpuLight> gpuLights;
    gpuLights.reserve(sceneLights.size() + 2u);
    m_domeEnvTexSlot = -1;

    bool foundDistantLight = false;
    float bestAreaLum      = -1.0f;
    m_primaryLightToDir    = glm::normalize(glm::vec3(0.55f, 0.78f, 0.42f));
    m_primaryLightColor    = glm::vec3(3.0f, 2.88f, 2.64f);

    for (const auto& light : sceneLights) {
        GpuLight gl{};
        const uint32_t typeIdx = static_cast<uint32_t>(light.type);
        const glm::vec3 emitDir = (glm::length(light.direction) > 1e-6f)
                                      ? glm::normalize(light.direction)
                                      : glm::vec3(0.0f, -1.0f, 0.0f);
        const float effIntensity = light.getEffectiveIntensity();

        gl.positionType       = glm::vec4(light.position, static_cast<float>(typeIdx));
        gl.directionIntensity = glm::vec4(emitDir, effIntensity);

        if (light.type == LightType::Distant && !foundDistantLight) {
            m_primaryLightToDir = glm::normalize(-emitDir);
            m_primaryLightColor = glm::max(light.color, glm::vec3(0.0f)) * effIntensity;
            foundDistantLight   = true;
        } else if (!foundDistantLight && light.type != LightType::Dome) {
            const float lum = effIntensity * (0.2126f * light.color.r + 0.7152f * light.color.g + 0.0722f * light.color.b);
            if (lum > bestAreaLum) {
                bestAreaLum = lum;
                glm::vec3 toLight = light.position - m_sceneCenter;
                m_primaryLightToDir = (glm::length(toLight) > 1e-4f) ? glm::normalize(toLight) : glm::normalize(-emitDir);
                m_primaryLightColor = glm::max(light.color, glm::vec3(0.0f)) * std::min(effIntensity, 8.0f);
            }
        }

        float param = 0.0f;
        float area  = 1.0f;
        if (light.type == LightType::Distant) {
            param = glm::radians(std::max(light.angle, 0.05f));
            area  = 1.0f;
        } else if (light.type == LightType::Rect) {
            param = 0.0f;
            area  = std::max(light.width * light.height, 1e-4f);
        } else if (light.type == LightType::Sphere) {
            param = std::max(light.radius, 1e-3f);
            area  = 4.0f * glm::pi<float>() * param * param;
        } else if (light.type == LightType::Disk) {
            param = std::max(light.radius, 1e-3f);
            area  = glm::pi<float>() * param * param;
        } else if (light.type == LightType::Dome) {
            param = 0.0f;
            area  = 1.0f;
        }

        int32_t envSlot = -1;
        if (!light.texturePath.empty()) {
            uint32_t loadedSlot = TextureManager::kInvalidSlot;
            if (const auto* mem = scene.findEmbeddedAsset(light.texturePath)) {
                TextureCreateParams tp{};
                tp.colorSpace      = (light.type == LightType::Dome) ? TextureColorSpace::Linear : TextureColorSpace::SRGB;
                tp.generateMipmaps = true;
                tp.clampToEdgeV    = (light.type == LightType::Dome);
                tp.flipVertically  = (light.type != LightType::Dome);
                tp.addressModeU    = vk::SamplerAddressMode::eRepeat;
                tp.addressModeV    = (light.type == LightType::Dome)
                                         ? vk::SamplerAddressMode::eClampToEdge
                                         : vk::SamplerAddressMode::eRepeat;
                loadedSlot = m_textureManager.loadTextureFromMemory(
                    context, light.texturePath, mem->data(), mem->size(), tp);
            } else {
                loadedSlot = (light.type == LightType::Dome)
                                 ? m_textureManager.loadEnvironmentHDR(context, light.texturePath)
                                 : m_textureManager.loadTexture(context, light.texturePath);
            }
            if (loadedSlot != TextureManager::kInvalidSlot && loadedSlot < kMaxBindlessTextures) {
                envSlot = static_cast<int32_t>(loadedSlot);
                if (light.type == LightType::Dome) {
                    m_domeEnvTexSlot = envSlot;
                }
            }
        }

        gl.colorParam     = glm::vec4(glm::max(light.color, glm::vec3(0.0f)), param);
        gl.tangentUWidth  = glm::vec4(light.tangentU, std::max(light.width, 1e-3f));
        gl.tangentVHeight = glm::vec4(light.tangentV, std::max(light.height, 1e-3f));
        gl.extra          = glm::vec4(light.normalize ? 1.0f : 0.0f,
                                      static_cast<float>(envSlot),
                                      area,
                                      0.0f);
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
            key.positionType       = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f); // Distant
            key.directionIntensity = glm::vec4(glm::normalize(glm::vec3(-0.6f, -0.8f, -0.5f)), 3.0f);
            key.colorParam         = glm::vec4(1.0f, 0.97f, 0.92f, glm::radians(1.0f));
            key.extra              = glm::vec4(0.0f, -1.0f, 1.0f, 0.0f);
            gpuLights.push_back(key);

            GpuLight dome{};
            dome.positionType       = glm::vec4(0.0f, 0.0f, 0.0f, 4.0f); // Dome
            dome.directionIntensity = glm::vec4(0.0f, -1.0f, 0.0f, 0.45f);
            dome.colorParam         = glm::vec4(0.45f, 0.52f, 0.62f, 0.0f);
            dome.extra              = glm::vec4(0.0f, -1.0f, 1.0f, 0.0f);
            gpuLights.push_back(dome);
        }
    }

    m_lightCount = static_cast<uint32_t>(gpuLights.size());
    return uploadStorageBuffer(context, m_lightBuffer, gpuLights);
}

bool SceneGpuBridge::rebuildPrototypesAndBLAS(VulkanContext& context, const Scene& scene) {
    destroyPrototypes(context);
    if (m_gpuSkinner.isInitialized()) {
        m_gpuSkinner.clearMeshes(context);
    }
    m_pendingGpuSkinning = false;

    const auto& sceneProtos = scene.getPrototypes();
    if (sceneProtos.empty()) {
        m_accelStructures.destroyAllBLAS(context);
        return true;
    }

    const bool useRT          = m_accelStructures.isRayTracingActive();
    const bool useBDA         = context.supportsBufferDeviceAddress();
    const bool useGpuSkinning = (m_gpuSkinningEnabled || scene.isGpuSkinningEnabled()) && m_gpuSkinner.isInitialized();

    // Index GPU skinned prototype data
    std::vector<bool> dynamicPrototypes(sceneProtos.size(), false);
    std::unordered_map<uint32_t, const GpuSkinnedMeshData*> skinnedProtoMap;
    if (useGpuSkinning) {
        for (const auto& sm : scene.getGpuSkinnedMeshes()) {
            if (sm.prototypeId >= 0 && static_cast<size_t>(sm.prototypeId) < sceneProtos.size()) {
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (!sm.restPositions.empty() &&
                    sm.jointIndices.size() == sm.restPositions.size() &&
                    sm.jointWeights.size() == sm.restPositions.size()) {
                    dynamicPrototypes[pid] = true;
                    skinnedProtoMap.emplace(pid, &sm);
                }
            }
        }
    }

    vk::BufferUsageFlags vtxUsage =
        vk::BufferUsageFlagBits::eVertexBuffer |
        vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferDst |
        vk::BufferUsageFlagBits::eTransferSrc;
    vk::BufferUsageFlags idxUsage =
        vk::BufferUsageFlagBits::eIndexBuffer |
        vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferDst;
    if (useBDA) {
        vtxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
        idxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    if (useRT) {
        vtxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        idxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
    }

    m_prototypes.resize(sceneProtos.size());
    std::vector<std::vector<BlasSubMeshBuildInput>> blasInputs(sceneProtos.size());
    std::vector<GpuVertex> mergedVerts;
    std::vector<uint32_t>  mergedIndices;

    for (size_t p = 0; p < sceneProtos.size(); ++p) {
        const Mesh& mesh    = sceneProtos[p];
        const auto& verts   = mesh.getVertices();
        const auto& indices = mesh.getIndices();
        if (verts.empty() || indices.size() < 3u) {
            continue;
        }

        const auto& normals  = mesh.getNormals();
        const auto& tangents = mesh.getTangents();
        const auto& uvs      = mesh.getUVs();
        const auto& colors   = mesh.getColors();

        const GpuSkinnedMeshData* skelData = nullptr;
        if (auto it = skinnedProtoMap.find(static_cast<uint32_t>(p)); it != skinnedProtoMap.end()) {
            if (it->second->restPositions.size() == verts.size()) {
                skelData = it->second;
            }
        }

        std::vector<GpuVertex> gpuVerts(verts.size());
        for (size_t v = 0; v < verts.size(); ++v) {
            const glm::vec3 pos = skelData ? skelData->restPositions[v] : verts[v];
            const glm::vec3 nrm = (skelData && v < skelData->restNormals.size())
                                      ? skelData->restNormals[v]
                                      : ((v < normals.size()) ? normals[v] : glm::vec3(0.0f, 1.0f, 0.0f));
            const glm::vec4 tan = (skelData && v < skelData->restTangents.size())
                                      ? skelData->restTangents[v]
                                      : ((v < tangents.size()) ? tangents[v] : glm::vec4(1.0f, 0.0f, 0.0f, 1.0f));
            const glm::vec2 uv  = (v < uvs.size()) ? uvs[v] : glm::vec2(0.0f, 0.0f);
            const glm::vec3 col = (v < colors.size()) ? colors[v] : glm::vec3(1.0f, 1.0f, 1.0f);

            gpuVerts[v].posU     = glm::vec4(pos, uv.x);
            gpuVerts[v].normalV  = glm::vec4(nrm, uv.y);
            gpuVerts[v].tangent  = tan;
            gpuVerts[v].colorPad = glm::vec4(col, 1.0f);
        }

        auto& gp = m_prototypes[p];
        const vk::DeviceSize vBytes = sizeof(GpuVertex) * gpuVerts.size();
        const vk::DeviceSize iBytes = sizeof(uint32_t) * indices.size();

        if (!gp.vertexBuffer.createVma(context, vBytes, vtxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !gp.vertexBuffer.uploadViaStaging(context, gpuVerts.data(), vBytes, 0)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload vertex buffer for prototype {}", p);
            return false;
        }
        if (!gp.indexBuffer.createVma(context, iBytes, idxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !gp.indexBuffer.uploadViaStaging(context, indices.data(), iBytes, 0)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload index buffer for prototype {}", p);
            return false;
        }

        gp.vertexCount        = static_cast<uint32_t>(gpuVerts.size());
        gp.indexCount         = static_cast<uint32_t>(indices.size());
        gp.mergedVertexOffset = static_cast<uint32_t>(mergedVerts.size());
        gp.mergedIndexOffset  = static_cast<uint32_t>(mergedIndices.size());
        gp.vertexBDA          = useBDA ? gp.vertexBuffer.getDeviceAddress(context) : 0;
        gp.indexBDA           = useBDA ? gp.indexBuffer.getDeviceAddress(context) : 0;
        gp.subMeshes          = mesh.getSubMeshes();
        if (gp.subMeshes.empty()) {
            SubMesh whole{};
            whole.indexOffset   = 0;
            whole.indexCount    = gp.indexCount;
            whole.materialIndex = mesh.getMaterialIndex();
            whole.name          = "default";
            gp.subMeshes.push_back(whole);
        }
        gp.valid = true;

        mergedVerts.insert(mergedVerts.end(), gpuVerts.begin(), gpuVerts.end());
        mergedIndices.insert(mergedIndices.end(), indices.begin(), indices.end());

        if (skelData) {
            const uint32_t maxJoints = std::max<uint32_t>(256u, static_cast<uint32_t>(skelData->skinningMatrices.size()));
            if (m_gpuSkinner.registerSkinnedMesh(context,
                                                 static_cast<uint32_t>(p),
                                                 gpuVerts,
                                                 skelData->jointIndices,
                                                 skelData->jointWeights,
                                                 gp.vertexBuffer.getBuffer(),
                                                 maxJoints)) {
                if (!skelData->skinningMatrices.empty()) {
                    m_gpuSkinner.uploadJointMatrices(
                        context, static_cast<uint32_t>(p), skelData->skinningMatrices);
                }
                m_pendingGpuSkinning = true;
            }
        }

        if (useRT) {
            blasInputs[p].reserve(gp.subMeshes.size());
            for (const auto& sm : gp.subMeshes) {
                BlasSubMeshBuildInput bi{};
                bi.vertexBufferAddress = gp.vertexBDA;
                bi.indexBufferAddress  = gp.indexBDA;
                bi.vertexCount         = gp.vertexCount;
                bi.vertexStride        = sizeof(GpuVertex);
                bi.indexOffset         = sm.indexOffset;
                bi.indexCount          = sm.indexCount;
                bi.opaque              = true;
                bi.allowUpdate         = dynamicPrototypes[p];
                blasInputs[p].push_back(bi);
            }
        }
    }

    // Upload unified scene vertex & index buffers for single-call vkCmdDrawIndexedIndirectCount
    if (!mergedVerts.empty() && !mergedIndices.empty()) {
        const vk::DeviceSize mvBytes = sizeof(GpuVertex) * mergedVerts.size();
        const vk::DeviceSize miBytes = sizeof(uint32_t) * mergedIndices.size();
        if (m_mergedVertexBuffer.createVma(
                context, mvBytes,
                vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) &&
            m_mergedVertexBuffer.uploadViaStaging(context, mergedVerts.data(), mvBytes, 0) &&
            m_mergedIndexBuffer.createVma(
                context, miBytes,
                vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) &&
            m_mergedIndexBuffer.uploadViaStaging(context, mergedIndices.data(), miBytes, 0)) {
            m_mergedVertexCount = static_cast<uint32_t>(mergedVerts.size());
            m_mergedIndexCount  = static_cast<uint32_t>(mergedIndices.size());
        } else {
            SPDLOG_WARN("SceneGpuBridge: Merged indirect buffers unavailable; falling back to per-prototype binds");
            m_mergedVertexBuffer.cleanup(context);
            m_mergedIndexBuffer.cleanup(context);
            m_mergedVertexCount = 0;
            m_mergedIndexCount  = 0;
        }
    }

    if (useRT) {
        return m_accelStructures.buildAllBLAS(context, blasInputs, dynamicPrototypes);
    }
    return true;
}

bool SceneGpuBridge::rebuildInstancesAndTLAS(VulkanContext& context, const Scene& scene) {
    const auto& instances = scene.getInstances();
    const auto& meshes    = scene.getMeshes();

    std::vector<GpuInstanceData>   gpuInstances;
    std::vector<GpuSubMeshRef>     gpuSubMeshRefs;
    std::vector<TlasInstanceInput> tlasInputs;
    m_drawCommands.clear();

    gpuInstances.reserve(instances.size());
    tlasInputs.reserve(instances.size());

    auto resolveMatIndex = [&](int32_t idx) -> uint32_t {
        if (idx >= 0 && static_cast<uint32_t>(idx) < m_defaultMaterialIndex) {
            return static_cast<uint32_t>(idx);
        }
        return m_defaultMaterialIndex;
    };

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

        const uint32_t gpuInstId     = static_cast<uint32_t>(gpuInstances.size());
        const uint32_t submeshOffset = static_cast<uint32_t>(gpuSubMeshRefs.size());

        const std::vector<SubMesh>* instSubMeshes = nullptr;
        if (inst.meshIndex < meshes.size() && !meshes[inst.meshIndex].subMeshes.empty() &&
            meshes[inst.meshIndex].subMeshes.size() == proto.subMeshes.size()) {
            instSubMeshes = &meshes[inst.meshIndex].subMeshes;
        }

        const bool validBounds = inst.worldBounds.isValid();
        const glm::vec3 bMin   = validBounds ? inst.worldBounds.getMin() : glm::vec3(0.0f);
        const glm::vec3 bMax   = validBounds ? inst.worldBounds.getMax() : glm::vec3(0.0f);

        uint32_t emittedSubMeshes = 0;
        for (size_t s = 0; s < proto.subMeshes.size(); ++s) {
            const SubMesh& pSm = proto.subMeshes[s];
            if (pSm.indexCount < 3u) {
                continue;
            }
            int32_t rawMat = pSm.materialIndex;
            if (instSubMeshes && (*instSubMeshes)[s].materialIndex >= 0) {
                rawMat = (*instSubMeshes)[s].materialIndex;
            } else if (rawMat < 0 && inst.materialIndex >= 0) {
                rawMat = inst.materialIndex;
            }
            const uint32_t matIdx      = resolveMatIndex(rawMat);
            const uint32_t subRefIndex = static_cast<uint32_t>(gpuSubMeshRefs.size());

            GpuSubMeshRef ref{};
            ref.vertexBDA     = proto.vertexBDA;
            ref.indexBDA      = proto.indexBDA;
            ref.indexOffset   = pSm.indexOffset;
            ref.indexCount    = pSm.indexCount;
            ref.materialIndex = matIdx;
            // Bit 0: isEmissive; Bits 1..31: gpuInstId for indirect multi-draw lookup in gbuffer.vert
            ref.flags = (gpuInstId << 1u) | (inst.isEmissive ? 1u : 0u);
            gpuSubMeshRefs.push_back(ref);

            DrawSubMeshCommand cmd{};
            cmd.prototypeId     = static_cast<uint32_t>(inst.prototypeId);
            cmd.instanceId      = gpuInstId;
            cmd.subMeshRefIndex = subRefIndex;
            cmd.indexOffset     = pSm.indexOffset;
            cmd.indexCount      = pSm.indexCount;
            cmd.materialIndex   = matIdx;
            cmd.worldBoundsMin  = bMin;
            cmd.worldBoundsMax  = bMax;
            cmd.hasValidBounds  = validBounds;
            cmd.isSkinned       = inst.isSkinned;
            m_drawCommands.push_back(cmd);

            ++emittedSubMeshes;
        }

        if (emittedSubMeshes == 0) {
            continue;
        }

        GpuInstanceData gi{};
        gi.model     = inst.transform;
        gi.prevModel = inst.prevTransform;
        gi.meta      = glm::uvec4(
            static_cast<uint32_t>(inst.prototypeId),
            submeshOffset,
            emittedSubMeshes,
            inst.isEmissive ? 1u : 0u);
        gpuInstances.push_back(gi);

        TlasInstanceInput ti{};
        ti.transform           = inst.transform;
        ti.instanceCustomIndex = gpuInstId;
        ti.blasIndex           = static_cast<uint32_t>(inst.prototypeId);
        ti.mask                = 0xFFu;
        tlasInputs.push_back(ti);
    }

    m_instanceCount = static_cast<uint32_t>(gpuInstances.size());

    if (!uploadStorageBuffer(context, m_instanceBuffer, gpuInstances) ||
        !uploadStorageBuffer(context, m_subMeshRefBuffer, gpuSubMeshRefs)) {
        return false;
    }

    if (m_accelStructures.isRayTracingActive()) {
        return m_accelStructures.buildTLAS(context, tlasInputs);
    }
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
        if (!pass->uploadVolumeData(
                context,
                vol.dimX,
                vol.dimY,
                vol.dimZ,
                vol.densityGrid,
                vol.emissionGrid,
                vol.worldBounds.getMin(),
                vol.worldBounds.getMax())) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload 3D volume '{}'", vol.primPath);
            pass->cleanup(context);
            return false;
        }
        pass->setSettings(makeVolumetricSettings(vol));

        GpuVolumeEntry entry{};
        entry.pass     = std::move(pass);
        entry.primPath = vol.primPath;
        entry.visible  = vol.visible;
        m_volumes.push_back(std::move(entry));

        SPDLOG_INFO("SceneGpuBridge: Uploaded 3D volume '{}' ({}x{}x{}, visible={})",
                    vol.primPath, vol.dimX, vol.dimY, vol.dimZ, vol.visible ? "true" : "false");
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

} // namespace usd_vk

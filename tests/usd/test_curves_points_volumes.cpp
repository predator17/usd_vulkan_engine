#include <catch2/catch_all.hpp>

#include "animation/player.hpp"
#include "scene/scene.hpp"
#include "scene/volume.hpp"
#include "usd/volume_extractor.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using Catch::Approx;
using usd_vk::AnimationPlayer;
using usd_vk::GpuSkinnedMeshData;
using usd_vk::LightType;
using usd_vk::MeshData;
using usd_vk::Scene;
using usd_vk::SceneHierarchyNode;
using usd_vk::SceneVariantSetInfo;
using usd_vk::SceneVolume;
using usd_vk::SkeletonInspectorData;
using usd_vk::VolumeExtractor;

namespace {

std::string dataPath(const std::string& relative) {
    return std::string(TEST_DATA_DIR) + "/" + relative;
}

struct TempFile {
    std::string path;

    TempFile(const std::string& filename, const std::string& content, bool binary = false)
        : path((std::filesystem::temp_directory_path() / filename).string()) {
        std::ofstream ofs(path, binary ? (std::ios::binary | std::ios::out) : std::ios::out);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

void verifyMeshGeometryValidity(const MeshData& mesh) {
    REQUIRE(mesh.isValid());
    REQUIRE(mesh.getVertexCount() > 0);
    REQUIRE(mesh.getIndexCount() > 0);
    REQUIRE(mesh.getIndexCount() % 3 == 0);
    REQUIRE(mesh.normals.size() == mesh.getVertexCount());
    REQUIRE(mesh.tangents.size() == mesh.getVertexCount());
    REQUIRE(mesh.texCoords.size() == mesh.getVertexCount());
    REQUIRE(mesh.localBounds.isValid());
    REQUIRE(mesh.worldBounds.isValid());

    for (uint32_t idx : mesh.indices) {
        REQUIRE(idx < mesh.getVertexCount());
    }

    for (size_t i = 0; i < mesh.getVertexCount(); ++i) {
        const glm::vec3& p = mesh.vertices[i];
        const glm::vec3& n = mesh.normals[i];
        const glm::vec4& t = mesh.tangents[i];
        const glm::vec2& uv = mesh.texCoords[i];

        REQUIRE(std::isfinite(p.x));
        REQUIRE(std::isfinite(p.y));
        REQUIRE(std::isfinite(p.z));
        REQUIRE(std::isfinite(n.x));
        REQUIRE(std::isfinite(n.y));
        REQUIRE(std::isfinite(n.z));
        REQUIRE(glm::length(n) == Approx(1.0f).margin(1e-3f));

        REQUIRE(std::isfinite(t.x));
        REQUIRE(std::isfinite(t.y));
        REQUIRE(std::isfinite(t.z));
        REQUIRE(std::abs(t.w) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::length(glm::vec3(t)) == Approx(1.0f).margin(1e-3f));
        REQUIRE(std::abs(glm::dot(glm::vec3(t), n)) <= 1e-3f);

        REQUIRE(std::isfinite(uv.x));
        REQUIRE(std::isfinite(uv.y));
    }
}

} // namespace

TEST_CASE("Scene 06: UsdGeomBasisCurves, UsdGeomPoints, and UsdVolVolume extraction",
          "[usd][curves][points][volumes][tier1]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/06_curves_points_volumes.usda")));

    REQUIRE(scene.getMeshCount() == 3);
    REQUIRE(scene.getVolumeCount() == 1);
    REQUIRE(scene.getLightCount() == 2);
    REQUIRE(scene.getCameraCount() == 1);
    REQUIRE(scene.getMaterialCount() == 3);

    SECTION("UsdGeomBasisCurves (FurTuftBundle) tubular tessellation & attributes") {
        const MeshData* fur = scene.findMeshByPath("/World/Geometry/FurTuftBundle");
        REQUIRE(fur != nullptr);
        verifyMeshGeometryValidity(*fur);

        // 28 strands * 3 cubic segments * 4 subdivs = 13 rings per strand; radialSegments=6 -> > 4000 tris
        REQUIRE(fur->getTriangleCount() > 4000);
        REQUIRE(fur->colors.size() == fur->getVertexCount());
        REQUIRE(fur->materialIndex >= 0);
        REQUIRE(fur->materialPath == "/World/Looks/Mat_GoldenFur");

        // Warm golden-brown colors: R > B everywhere
        float minR = 10.0f;
        float maxR = 0.0f;
        for (const glm::vec3& c : fur->colors) {
            REQUIRE(std::isfinite(c.r));
            REQUIRE(std::isfinite(c.g));
            REQUIRE(std::isfinite(c.b));
            REQUIRE(c.r > c.b);
            minR = std::min(minR, c.r);
            maxR = std::max(maxR, c.r);
        }
        // Varying root-to-tip gradient must span a noticeable range
        REQUIRE((maxR - minR) > 0.35f);

        // Translated to (-1.2, 0, 0.15)
        REQUIRE(fur->translation.x == Approx(-1.2f).margin(1e-4f));
        REQUIRE(fur->worldBounds.getCenter().x == Approx(-1.2f).margin(0.25f));
        REQUIRE(fur->worldBounds.getMax().y > 0.8f);
    }

    SECTION("UsdGeomPoints (LuminousParticles) icosahedron splats, radii & colors") {
        const MeshData* pts = scene.findMeshByPath("/World/Geometry/LuminousParticles");
        REQUIRE(pts != nullptr);
        verifyMeshGeometryValidity(*pts);

        // 48 authored points * 12 icosahedron vertices = 576 vertices, * 20 tris = 960 triangles
        REQUIRE(pts->getVertexCount() == 48u * 12u);
        REQUIRE(pts->getTriangleCount() == 48u * 20u);
        REQUIRE(pts->colors.size() == pts->getVertexCount());
        REQUIRE(pts->materialIndex >= 0);
        REQUIRE(pts->materialPath == "/World/Looks/Mat_LuminousParticles");
        REQUIRE(pts->isEmissive);

        // Distinct per-point colors from the 4-hue luminous palette
        std::set<int> distinctColorBuckets;
        float minSplatRadius = 1e9f;
        float maxSplatRadius = 0.0f;
        for (size_t ptIdx = 0; ptIdx < 48; ++ptIdx) {
            const glm::vec3 c = pts->colors[ptIdx * 12u];
            const int key = static_cast<int>(std::round(c.r * 10.0f)) * 10000 +
                            static_cast<int>(std::round(c.g * 10.0f)) * 100 + static_cast<int>(std::round(c.b * 10.0f));
            distinctColorBuckets.insert(key);

            // Compute centroid and verify every icosahedron vertex sits at exact per-point radius (width * 0.5)
            glm::vec3 center(0.0f);
            for (size_t v = 0; v < 12; ++v) {
                center += pts->vertices[ptIdx * 12u + v];
            }
            center /= 12.0f;
            const float r0 = glm::length(pts->vertices[ptIdx * 12u] - center);
            for (size_t v = 1; v < 12; ++v) {
                REQUIRE(glm::length(pts->vertices[ptIdx * 12u + v] - center) == Approx(r0).margin(1e-4f));
            }
            minSplatRadius = std::min(minSplatRadius, r0);
            maxSplatRadius = std::max(maxSplatRadius, r0);
        }
        REQUIRE(distinctColorBuckets.size() == 4);
        // Varying widths [0.048..0.120] -> radii [0.024..0.060]
        REQUIRE(minSplatRadius < 0.03f);
        REQUIRE(maxSplatRadius > 0.05f);
    }

    SECTION("UsdVolVolume (CloudPlume) 3D density + emission grids & metadata") {
        const SceneVolume* vol = scene.findVolumeByPath("/World/Volumes/CloudPlume");
        REQUIRE(vol != nullptr);
        REQUIRE(vol->isValid());
        REQUIRE(vol->visible);
        REQUIRE(vol->dimX == 32u);
        REQUIRE(vol->dimY == 32u);
        REQUIRE(vol->dimZ == 32u);
        REQUIRE(vol->densityGrid.size() == 32u * 32u * 32u);
        REQUIRE(vol->emissionGrid.size() == 32u * 32u * 32u);

        REQUIRE(vol->scatteringAlbedo.r == Approx(0.94f).margin(1e-4f));
        REQUIRE(vol->scatteringAlbedo.g == Approx(0.96f).margin(1e-4f));
        REQUIRE(vol->scatteringAlbedo.b == Approx(1.00f).margin(1e-4f));
        REQUIRE(vol->densityScale == Approx(1.65f).margin(1e-4f));
        REQUIRE(vol->absorptionScale == Approx(0.18f).margin(1e-4f));
        REQUIRE(vol->anisotropy == Approx(0.45f).margin(1e-4f));
        REQUIRE(vol->emissionIntensity == Approx(0.35f).margin(1e-4f));

        // World bounds: extent [-0.85, 0.85]^3 + translate (1.25, 1.15, -0.15)
        REQUIRE(vol->worldBounds.getMin().x == Approx(0.40f).margin(1e-4f));
        REQUIRE(vol->worldBounds.getMin().y == Approx(0.30f).margin(1e-4f));
        REQUIRE(vol->worldBounds.getMin().z == Approx(-1.00f).margin(1e-4f));
        REQUIRE(vol->worldBounds.getMax().x == Approx(2.10f).margin(1e-4f));
        REQUIRE(vol->worldBounds.getMax().y == Approx(2.00f).margin(1e-4f));
        REQUIRE(vol->worldBounds.getMax().z == Approx(0.70f).margin(1e-4f));

        // Verify bound UsdVolOpenVDBAsset field metadata
        REQUIRE(vol->fields.size() == 2);
        bool hasDensityField = false;
        bool hasEmissionField = false;
        for (const auto& f : vol->fields) {
            if (f.relationshipName == "density") {
                hasDensityField = true;
                REQUIRE(f.fieldName == "density");
                REQUIRE(f.fieldClass == "fogVolume");
                REQUIRE(f.fieldDataType == "float");
            } else if (f.relationshipName == "emission") {
                hasEmissionField = true;
                REQUIRE(f.fieldName == "emission");
                REQUIRE(f.fieldClass == "fogVolume");
                REQUIRE(f.fieldDataType == "float");
            }
        }
        REQUIRE(hasDensityField);
        REQUIRE(hasEmissionField);

        // Verify 3D voxel grids are finite, non-negative, non-zero in interior, and faded at corner
        float maxDensity = 0.0f;
        float maxEmission = 0.0f;
        size_t nonZeroDensity = 0;
        size_t nonZeroEmission = 0;

        for (size_t i = 0; i < vol->voxelCount(); ++i) {
            const float d = vol->densityGrid[i];
            const float e = vol->emissionGrid[i];
            REQUIRE(std::isfinite(d));
            REQUIRE(std::isfinite(e));
            REQUIRE(d >= 0.0f);
            REQUIRE(e >= 0.0f);
            maxDensity = std::max(maxDensity, d);
            maxEmission = std::max(maxEmission, e);
            if (d > 1e-4f) {
                ++nonZeroDensity;
            }
            if (e > 1e-4f) {
                ++nonZeroEmission;
            }
        }

        REQUIRE(maxDensity > 0.25f);
        REQUIRE(nonZeroDensity > 2000u);
        REQUIRE(maxEmission > 0.05f);
        REQUIRE(nonZeroEmission > 200u);
        REQUIRE(vol->densityGrid[0] == Approx(0.0f).margin(1e-6f));
    }

    SECTION("Lights and Camera in Scene 06") {
        const auto* sun = scene.findLightByPath("/World/Lights/SunLight");
        const auto* fill = scene.findLightByPath("/World/Lights/WarmFillRectLight");
        const auto* cam = scene.findCameraByPath("/World/MainCamera");
        REQUIRE(sun != nullptr);
        REQUIRE(sun->type == LightType::Distant);
        REQUIRE(fill != nullptr);
        REQUIRE(fill->type == LightType::Rect);
        REQUIRE(cam != nullptr);
    }
}

TEST_CASE("MeshExtractor: BasisCurves linear, bezier, bspline, catmullRom, and pinned/periodic wraps",
          "[usd][curves]") {
    TempFile curvesFile(
        "usd_vk_test_all_basis_curves.usda",
        "#usda 1.0\n"
        "(\n"
        "    defaultPrim = \"World\"\n"
        "    metersPerUnit = 1.0\n"
        "    upAxis = \"Y\"\n"
        ")\n"
        "def Xform \"World\" {\n"
        "    def BasisCurves \"LinearCurve\" {\n"
        "        uniform token type = \"linear\"\n"
        "        int[] curveVertexCounts = [3]\n"
        "        point3f[] points = [(0, 0, 0), (0, 1, 0), (1, 2, 0)]\n"
        "        float[] widths = [0.1] (interpolation = \"constant\")\n"
        "    }\n"
        "    def BasisCurves \"BezierCurve\" {\n"
        "        uniform token type = \"cubic\"\n"
        "        uniform token basis = \"bezier\"\n"
        "        int[] curveVertexCounts = [7]\n"
        "        point3f[] points = [(0,0,0), (0,0.5,0), (0.5,1,0), (1,1,0), (1.5,1,0), (2,0.5,0), (2,0,0)]\n"
        "        float[] widths = [0.08, 0.04, 0.02] (interpolation = \"varying\")\n"
        "        color3f[] primvars:displayColor = [(1, 0, 0)] (interpolation = \"uniform\")\n"
        "    }\n"
        "    def BasisCurves \"CatmullPinned\" {\n"
        "        uniform token type = \"cubic\"\n"
        "        uniform token basis = \"catmullRom\"\n"
        "        uniform token wrap = \"pinned\"\n"
        "        int[] curveVertexCounts = [4]\n"
        "        point3f[] points = [(0,0,0), (0,1,0), (1,2,0), (2,2,0)]\n"
        "        float[] widths = [0.1, 0.08, 0.06, 0.04] (interpolation = \"vertex\")\n"
        "    }\n"
        "    def BasisCurves \"PeriodicRing\" {\n"
        "        uniform token type = \"cubic\"\n"
        "        uniform token basis = \"bspline\"\n"
        "        uniform token wrap = \"periodic\"\n"
        "        int[] curveVertexCounts = [4]\n"
        "        point3f[] points = [(1,0,0), (0,0,1), (-1,0,0), (0,0,-1)]\n"
        "        float[] widths = [0.06] (interpolation = \"uniform\")\n"
        "        normal3f[] normals = [(0,1,0)] (interpolation = \"constant\")\n"
        "        texCoord2f[] primvars:st = [(0.25, 0.75)] (interpolation = \"constant\")\n"
        "    }\n"
        "}\n");

    Scene scene;
    REQUIRE(scene.load(curvesFile.path));
    REQUIRE(scene.getMeshCount() == 4);

    const MeshData* lin = scene.findMeshByPath("/World/LinearCurve");
    const MeshData* bez = scene.findMeshByPath("/World/BezierCurve");
    const MeshData* cr = scene.findMeshByPath("/World/CatmullPinned");
    const MeshData* per = scene.findMeshByPath("/World/PeriodicRing");
    REQUIRE(lin != nullptr);
    REQUIRE(bez != nullptr);
    REQUIRE(cr != nullptr);
    REQUIRE(per != nullptr);

    verifyMeshGeometryValidity(*lin);
    verifyMeshGeometryValidity(*bez);
    verifyMeshGeometryValidity(*cr);
    verifyMeshGeometryValidity(*per);

    // Bezier curve spans x in [0, 2]
    REQUIRE(bez->localBounds.getMin().x <= 0.05f);
    REQUIRE(bez->localBounds.getMax().x >= 1.95f);
    REQUIRE(bez->colors.size() == bez->getVertexCount());
    REQUIRE(bez->colors[0].r == Approx(1.0f));

    // Pinned Catmull-Rom passes through P[0]=(0,0,0) and P[3]=(2,2,0)
    REQUIRE(cr->localBounds.getMin().x <= 0.05f);
    REQUIRE(cr->localBounds.getMax().x >= 1.95f);
    REQUIRE(cr->localBounds.getMax().y >= 1.95f);

    // Periodic ring preserves authored constant primvars:st UVs
    REQUIRE(per->texCoords[0].x == Approx(0.25f).margin(1e-5f));
    REQUIRE(per->texCoords[0].y == Approx(0.75f).margin(1e-5f));
}

TEST_CASE("VolumeExtractor: OpenVDB header validation and filePath resolution", "[usd][volumes]") {
    // Construct a minimal 16-byte valid OpenVDB header: " BDV\0\0\0\0" + uint32 fileVersion = 224 + libVersion = 10
    std::string validVdbBytes(16, '\0');
    validVdbBytes[0] = 0x20;
    validVdbBytes[1] = 'B';
    validVdbBytes[2] = 'D';
    validVdbBytes[3] = 'V';
    const uint32_t ver = 224u;
    std::memcpy(&validVdbBytes[8], &ver, sizeof(uint32_t));

    TempFile validVdb("usd_vk_test_valid.vdb", validVdbBytes, true);
    TempFile invalidVdb("usd_vk_test_invalid.vdb", "NOT_AN_OPENVDB_FILE", true);

    uint32_t parsedVersion = 0;
    REQUIRE(VolumeExtractor::validateOpenVDBHeader(validVdb.path, &parsedVersion));
    REQUIRE(parsedVersion == 224u);
    REQUIRE_FALSE(VolumeExtractor::validateOpenVDBHeader(invalidVdb.path));
    REQUIRE_FALSE(VolumeExtractor::validateOpenVDBHeader("/nonexistent/missing_grid.vdb"));

    TempFile volScene("usd_vk_test_vdb_scene.usda", "#usda 1.0\n"
                                                    "(\n"
                                                    "    defaultPrim = \"World\"\n"
                                                    "    metersPerUnit = 1.0\n"
                                                    "    upAxis = \"Y\"\n"
                                                    ")\n"
                                                    "def Xform \"World\" {\n"
                                                    "    def Volume \"TestCloud\" {\n"
                                                    "        float3[] extent = [(-1, -1, -1), (1, 1, 1)]\n"
                                                    "        rel field:density = </World/TestCloud/Grid>\n"
                                                    "        custom token vol:plumeStyle = \"cloud\"\n"
                                                    "        custom int vol:resolution = 16\n"
                                                    "        def OpenVDBAsset \"Grid\" {\n"
                                                    "            token fieldName = \"density\"\n"
                                                    "            token fieldDataType = \"float\"\n"
                                                    "            token fieldClass = \"fogVolume\"\n"
                                                    "            asset filePath = @" +
                                                        validVdb.path +
                                                        "@\n"
                                                        "        }\n"
                                                        "    }\n"
                                                        "}\n");

    Scene scene;
    REQUIRE(scene.load(volScene.path));
    REQUIRE(scene.getVolumeCount() == 1);
    const SceneVolume* vol = scene.findVolumeByPath("/World/TestCloud");
    REQUIRE(vol != nullptr);
    REQUIRE(vol->dimX == 16u);
    REQUIRE(vol->densityFilePath == validVdb.path);
    REQUIRE(vol->fields.size() == 1);
    REQUIRE(vol->fields[0].vdbFileExists);
    REQUIRE(vol->fields[0].vdbHeaderValid);
}

TEST_CASE("Scene: SceneHierarchyNode tree, visibility cascade, and SceneVariantSetInfo", "[usd][hierarchy]") {
    SECTION("Hierarchy tree & visibility toggling on Scene 06") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/06_curves_points_volumes.usda")));

        const auto& hier = scene.getHierarchy();
        REQUIRE_FALSE(hier.empty());

        // Root node is /World with parentIndex == -1
        REQUIRE(hier[0].primPath == "/World");
        REQUIRE(hier[0].parentIndex == -1);
        REQUIRE(hier[0].worldBounds.isValid());
        REQUIRE_FALSE(hier[0].childrenIndices.empty());

        // Parent-child links are mutually consistent
        for (size_t i = 0; i < hier.size(); ++i) {
            for (int32_t childIdx : hier[i].childrenIndices) {
                REQUIRE(childIdx >= 0);
                REQUIRE(static_cast<size_t>(childIdx) < hier.size());
                REQUIRE(hier[static_cast<size_t>(childIdx)].parentIndex == static_cast<int32_t>(i));
            }
        }

        // Leaf visibility toggle updates MeshData, SceneInstance, and transformRevision (NOT geometryRevision)
        REQUIRE(scene.isPrimVisible("/World/Geometry/FurTuftBundle"));
        const uint64_t geomRev0 = scene.getGeometryRevision();
        const uint64_t xfRev0 = scene.getTransformRevision();

        REQUIRE(scene.setPrimVisible("/World/Geometry/FurTuftBundle", false));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Geometry/FurTuftBundle"));
        REQUIRE(scene.getGeometryRevision() == geomRev0);
        REQUIRE(scene.getTransformRevision() == xfRev0 + 1);

        const MeshData* fur = scene.findMeshByPath("/World/Geometry/FurTuftBundle");
        REQUIRE(fur != nullptr);
        REQUIRE_FALSE(fur->visible);

        // Restore leaf visibility
        REQUIRE(scene.setPrimVisible("/World/Geometry/FurTuftBundle", true));
        REQUIRE(scene.isPrimVisible("/World/Geometry/FurTuftBundle"));
        REQUIRE(scene.findMeshByPath("/World/Geometry/FurTuftBundle")->visible);

        // Parent visibility cascade hides all descendants without losing their individual local states
        REQUIRE(scene.setPrimVisible("/World/Geometry", false));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Geometry"));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Geometry/GroundPlane"));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Geometry/FurTuftBundle"));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Geometry/LuminousParticles"));
        REQUIRE_FALSE(scene.findMeshByPath("/World/Geometry/GroundPlane")->visible);

        REQUIRE(scene.setPrimVisible("/World/Geometry", true));
        REQUIRE(scene.isPrimVisible("/World/Geometry/GroundPlane"));
        REQUIRE(scene.isPrimVisible("/World/Geometry/FurTuftBundle"));
        REQUIRE(scene.isPrimVisible("/World/Geometry/LuminousParticles"));

        // Volume visibility toggle
        REQUIRE(scene.setPrimVisible("/World/Volumes/CloudPlume", false));
        REQUIRE_FALSE(scene.isPrimVisible("/World/Volumes/CloudPlume"));
        REQUIRE_FALSE(scene.findVolumeByPath("/World/Volumes/CloudPlume")->visible);
        REQUIRE(scene.setPrimVisible("/World/Volumes/CloudPlume", true));
        REQUIRE(scene.findVolumeByPath("/World/Volumes/CloudPlume")->visible);

        // Unknown prim path returns false cleanly
        REQUIRE_FALSE(scene.isPrimVisible("/World/DoesNotExist"));
        REQUIRE_FALSE(scene.setPrimVisible("/World/DoesNotExist", false));
    }

    SECTION("Pure-STL SceneVariantSetInfo & setVariantSelection error handling") {
        Scene unloaded;
        REQUIRE_FALSE(unloaded.setVariantSelection("/World/ReferencedHero", "lodVariant", "low"));

        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/04_usd_composition_instancing.usda")));

        const auto& vsets = scene.getVariantSets();
        REQUIRE_FALSE(vsets.empty());

        bool foundLod = false;
        for (const SceneVariantSetInfo& vs : vsets) {
            if (vs.primPath == "/World/ReferencedHero" && vs.variantSetName == "lodVariant") {
                foundLod = true;
                REQUIRE(vs.currentSelection == "high");
                REQUIRE(vs.variants.size() == 2);
            }
        }
        REQUIRE(foundLod);

        // Error handling: invalid prim, invalid set, invalid variant name
        const uint64_t revBefore = scene.getRevision();
        REQUIRE_FALSE(scene.setVariantSelection("/Nonexistent/Prim", "lodVariant", "low"));
        REQUIRE_FALSE(scene.setVariantSelection("/World/ReferencedHero", "noSuchSet", "low"));
        REQUIRE_FALSE(scene.setVariantSelection("/World/ReferencedHero", "lodVariant", "ultra_fake"));
        REQUIRE(scene.getRevision() == revBefore);

        // Valid switch updates SceneVariantSetInfo cleanly
        REQUIRE(scene.setVariantSelection("/World/ReferencedHero", "lodVariant", "low"));
        REQUIRE(scene.getRevision() > revBefore);

        bool updatedToLow = false;
        for (const SceneVariantSetInfo& vs : scene.getVariantSets()) {
            if (vs.primPath == "/World/ReferencedHero" && vs.variantSetName == "lodVariant") {
                updatedToLow = (vs.currentSelection == "low");
            }
        }
        REQUIRE(updatedToLow);
    }
}

TEST_CASE("Scene: SkeletonInspectorData & GpuSkinnedMeshData match CPU UsdSkel (<= 1e-4)",
          "[usd][skel][gpu-skinning]") {
    SECTION("walk_cycle.usda 19-joint rig & GPU LBS parity across keyframes") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/walk_cycle.usda")));
        REQUIRE_FALSE(scene.isGpuSkinningEnabled());

        // SkeletonInspectorData hierarchy check
        const auto& inspectors = scene.getSkeletonInspectors();
        REQUIRE(inspectors.size() == 1);
        const SkeletonInspectorData& insp = inspectors[0];
        REQUIRE(insp.skeletonPath == "/WalkCharacter/Skeleton");
        REQUIRE(insp.jointCount == 19u);
        REQUIRE(insp.jointNames.size() == 19u);
        REQUIRE(insp.jointParents.size() == 19u);
        REQUIRE(insp.animatedWorldTransforms.size() == 19u);
        REQUIRE(insp.jointParents[0] == -1); // Hips root
        REQUIRE(insp.jointParents[1] == 0);  // Spine -> Hips
        REQUIRE(insp.jointParents[2] == 1);  // Chest -> Spine
        for (uint32_t j = 1; j < insp.jointCount; ++j) {
            REQUIRE(insp.jointParents[j] >= 0);
            REQUIRE(insp.jointParents[j] < static_cast<int32_t>(j));
        }

        // GpuSkinnedMeshData structure check
        REQUIRE(scene.getGpuSkinnedMeshes().size() == 1);
        {
            const GpuSkinnedMeshData& gpu = scene.getGpuSkinnedMeshes()[0];
            REQUIRE(gpu.prototypeId >= 0);
            REQUIRE(gpu.restPositions.size() == scene.getMeshes()[0].getVertexCount());
            REQUIRE(gpu.restNormals.size() == gpu.restPositions.size());
            REQUIRE(gpu.restTangents.size() == gpu.restPositions.size());
            REQUIRE(gpu.jointIndices.size() == gpu.restPositions.size());
            REQUIRE(gpu.jointWeights.size() == gpu.restPositions.size());
            REQUIRE(gpu.skinningMatrices.size() == 19u);
        }

        // Verify GPU LBS matches CPU UsdSkel across animation frames to <= 1e-4
        const double testFrames[] = {0.0, 3.0, 6.0, 12.0, 18.0, 24.0};
        for (double frame : testFrames) {
            scene.updateAnimationAtTimeCode(frame);

            const MeshData* cpuBody = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
            REQUIRE(cpuBody != nullptr);
            const GpuSkinnedMeshData& gpu = scene.getGpuSkinnedMeshes()[0];
            REQUIRE(gpu.skinningMatrices.size() == 19u);

            float maxPosErr = 0.0f;
            float maxNrmErr = 0.0f;
            for (size_t v = 0; v < gpu.restPositions.size(); ++v) {
                const glm::uvec4 idx = gpu.jointIndices[v];
                const glm::vec4 w = gpu.jointWeights[v];

                const glm::mat4 skinMat = w.x * gpu.skinningMatrices[idx.x] + w.y * gpu.skinningMatrices[idx.y] +
                                          w.z * gpu.skinningMatrices[idx.z] + w.w * gpu.skinningMatrices[idx.w];

                const glm::vec3 gpuPos = glm::vec3(skinMat * glm::vec4(gpu.restPositions[v], 1.0f));
                const glm::mat3 normalMat = glm::inverseTranspose(glm::mat3(skinMat));
                const glm::vec3 gpuNrm = glm::normalize(normalMat * gpu.restNormals[v]);

                maxPosErr = std::max(maxPosErr, glm::length(gpuPos - cpuBody->vertices[v]));
                maxNrmErr = std::max(maxNrmErr, glm::length(gpuNrm - cpuBody->normals[v]));
            }

            INFO("Frame " << frame << ": maxPosErr=" << maxPosErr << ", maxNrmErr=" << maxNrmErr);
            REQUIRE(maxPosErr <= 1e-4f);
            REQUIRE(maxNrmErr <= 1e-4f);
        }

        // Toggle GPU skinning ON: vertices revert to rest pose, animation updates transformRevision ONLY
        scene.setGpuSkinningEnabled(true);
        REQUIRE(scene.isGpuSkinningEnabled());

        const MeshData* restBody = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
        const GpuSkinnedMeshData& gpuRef = scene.getGpuSkinnedMeshes()[0];
        for (size_t v = 0; v < restBody->vertices.size(); ++v) {
            REQUIRE(glm::length(restBody->vertices[v] - gpuRef.restPositions[v]) <= 1e-6f);
        }

        const uint64_t geomRevBefore = scene.getGeometryRevision();
        const uint64_t xfRevBefore = scene.getTransformRevision();
        scene.updateAnimationAtTimeCode(6.0);
        REQUIRE(scene.getGeometryRevision() == geomRevBefore);
        REQUIRE(scene.getTransformRevision() > xfRevBefore);
        REQUIRE(scene.getSkeletonInspectors()[0].animatedWorldTransforms[0][3][1] == Approx(0.99f).margin(1e-4f));

        // Toggle back to CPU skinning: CPU deformation resumes cleanly
        scene.setGpuSkinningEnabled(false);
        REQUIRE_FALSE(scene.isGpuSkinningEnabled());
        const MeshData* cpuResumed = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
        float maxResumeDelta = 0.0f;
        for (size_t v = 0; v < cpuResumed->vertices.size(); ++v) {
            maxResumeDelta = std::max(maxResumeDelta, glm::length(cpuResumed->vertices[v] - gpuRef.restPositions[v]));
        }
        REQUIRE(maxResumeDelta > 0.03f);
    }

    SECTION("Multi-bone weighted LBS with non-identity geomBindTransform matches CPU UsdSkel (<= 1e-4)") {
        TempFile blendedSkel("usd_vk_test_blended_geom_bind.usda",
                             "#usda 1.0\n"
                             "(\n"
                             "    defaultPrim = \"Rig\"\n"
                             "    startTimeCode = 0\n"
                             "    endTimeCode = 10\n"
                             "    timeCodesPerSecond = 24\n"
                             "    metersPerUnit = 1.0\n"
                             "    upAxis = \"Y\"\n"
                             ")\n"
                             "def SkelRoot \"Rig\" {\n"
                             "    def Skeleton \"Skel\" (\n"
                             "        prepend apiSchemas = [\"SkelBindingAPI\"]\n"
                             "    ) {\n"
                             "        uniform token[] joints = [\"Root\", \"Root/Tip\"]\n"
                             "        uniform matrix4d[] bindTransforms = [\n"
                             "            ((1,0,0,0), (0,1,0,0), (0,0,1,0), (0,0,0,1)),\n"
                             "            ((1,0,0,0), (0,1,0,0), (0,0,1,0), (0,1,0,1))\n"
                             "        ]\n"
                             "        uniform matrix4d[] restTransforms = [\n"
                             "            ((1,0,0,0), (0,1,0,0), (0,0,1,0), (0,0,0,1)),\n"
                             "            ((1,0,0,0), (0,1,0,0), (0,0,1,0), (0,1,0,1))\n"
                             "        ]\n"
                             "        rel skel:animationSource = </Rig/Anim>\n"
                             "    }\n"
                             "    def SkelAnimation \"Anim\" {\n"
                             "        uniform token[] joints = [\"Root\", \"Root/Tip\"]\n"
                             "        float3[] translations.timeSamples = {\n"
                             "            0: [(0, 0, 0), (0, 1, 0)],\n"
                             "            10: [(0.2, 0.1, 0), (0, 1, 0)]\n"
                             "        }\n"
                             "        quatf[] rotations.timeSamples = {\n"
                             "            0: [(1, 0, 0, 0), (1, 0, 0, 0)],\n"
                             "            10: [(0.9659258, 0, 0, 0.2588190), (0.9238795, 0, 0, 0.3826834)]\n"
                             "        }\n"
                             "        half3[] scales = [(1, 1, 1), (1, 1, 1)]\n"
                             "    }\n"
                             "    def Mesh \"Ribbon\" (\n"
                             "        prepend apiSchemas = [\"SkelBindingAPI\"]\n"
                             "    ) {\n"
                             "        int[] faceVertexCounts = [3]\n"
                             "        int[] faceVertexIndices = [0, 1, 2]\n"
                             "        point3f[] points = [(0, 0, 0), (1, 0, 0), (0.5, 1, 0)]\n"
                             "        matrix4d primvars:skel:geomBindTransform = ((1,0,0,0), (0,1,0,0), (0,0,1,0), "
                             "(0.5, 0.25, -0.1, 1))\n"
                             "        int[] primvars:skel:jointIndices = [0, 1, 0, 1, 0, 1] (\n"
                             "            elementSize = 2\n"
                             "            interpolation = \"vertex\"\n"
                             "        )\n"
                             "        float[] primvars:skel:jointWeights = [1.0, 0.0, 0.65, 0.35, 0.2, 0.8] (\n"
                             "            elementSize = 2\n"
                             "            interpolation = \"vertex\"\n"
                             "        )\n"
                             "        rel skel:skeleton = </Rig/Skel>\n"
                             "    }\n"
                             "}\n");

        Scene scene;
        REQUIRE(scene.load(blendedSkel.path));
        scene.updateAnimationAtTimeCode(10.0);

        const MeshData* cpuMesh = scene.findMeshByPath("/Rig/Ribbon");
        REQUIRE(cpuMesh != nullptr);
        REQUIRE(scene.getGpuSkinnedMeshes().size() == 1);
        const GpuSkinnedMeshData& gpu = scene.getGpuSkinnedMeshes()[0];

        // Non-identity geomBindTransform translated by (0.5, 0.25, -0.1)
        REQUIRE(gpu.geomBindTransform[3][0] == Approx(0.5f).margin(1e-5f));
        REQUIRE(gpu.geomBindTransform[3][1] == Approx(0.25f).margin(1e-5f));
        REQUIRE(gpu.geomBindTransform[3][2] == Approx(-0.1f).margin(1e-5f));

        float maxPosErr = 0.0f;
        for (size_t v = 0; v < gpu.restPositions.size(); ++v) {
            const glm::uvec4 idx = gpu.jointIndices[v];
            const glm::vec4 w = gpu.jointWeights[v];
            const glm::mat4 skinMat = w.x * gpu.skinningMatrices[idx.x] + w.y * gpu.skinningMatrices[idx.y] +
                                      w.z * gpu.skinningMatrices[idx.z] + w.w * gpu.skinningMatrices[idx.w];
            const glm::vec3 gpuPos = glm::vec3(skinMat * glm::vec4(gpu.restPositions[v], 1.0f));
            maxPosErr = std::max(maxPosErr, glm::length(gpuPos - cpuMesh->vertices[v]));
        }
        REQUIRE(maxPosErr <= 1e-4f);
    }
}

TEST_CASE("Scene: geometryRevision vs transformRevision separation", "[usd][revisions]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/spinning_cube.usda")));

    const uint64_t geomRev0 = scene.getGeometryRevision();
    const uint64_t xfRev0 = scene.getTransformRevision();
    const uint64_t rev0 = scene.getRevision();

    // Rigid transform animation bumps transformRevision & revision ONLY, NOT geometryRevision
    scene.updateAnimationAtTimeCode(25.0);
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getTransformRevision() == xfRev0 + 1);
    REQUIRE(scene.getRevision() == rev0 + 1);

    // Repeating same timecode with zero change bumps neither revision
    scene.updateAnimationAtTimeCode(25.0);
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getTransformRevision() == xfRev0 + 1);
    REQUIRE(scene.getRevision() == rev0 + 1);
}

TEST_CASE(
    "AnimationPlayer: Comprehensive play/pause/stop, reverse speed, loop vs clamp, stepFrames, and seekNormalized",
    "[usd][animation]") {
    SECTION("Play, pause, stop, and togglePlayback") {
        AnimationPlayer player(10.0, 110.0, 25.0);
        REQUIRE(player.hasAnimation());
        REQUIRE(player.isPaused());
        REQUIRE(player.getCurrentTimeCode() == Approx(10.0));
        REQUIRE(player.getDurationSeconds() == Approx(4.0));

        player.togglePlayback();
        REQUIRE(player.isPlaying());
        REQUIRE(player.update(1.0) == Approx(35.0)); // 10 + 25

        player.togglePlayback();
        REQUIRE(player.isPaused());
        REQUIRE(player.update(1.0) == Approx(35.0)); // paused: no advance

        // Zero or negative deltaSeconds is a no-op
        player.play();
        REQUIRE(player.update(0.0) == Approx(35.0));
        REQUIRE(player.update(-0.5) == Approx(35.0));

        player.stop();
        REQUIRE(player.isPaused());
        REQUIRE(player.getCurrentTimeCode() == Approx(10.0));
    }

    SECTION("Negative speed reverse playback with loop vs clamp") {
        AnimationPlayer player(0.0, 100.0, 20.0);
        player.seekTimeCode(10.0);
        player.setSpeed(-1.0);
        player.setLooping(true);
        player.play();

        // 10 - 1.0 * 20 = -10 -> wraps modulo 100 to 90
        REQUIRE(player.update(1.0) == Approx(90.0).margin(1e-6));
        REQUIRE(player.isPlaying());

        // Non-looping reverse clamps to startTimeCode and auto-pauses
        player.setLooping(false);
        player.seekTimeCode(15.0);
        player.play();
        REQUIRE(player.update(2.0) == Approx(0.0).margin(1e-6));
        REQUIRE(player.isPaused());

        // Speed clamping to [-10, 10]
        player.setSpeed(-25.0);
        REQUIRE(player.getSpeed() == Approx(-10.0));
        player.setSpeed(25.0);
        REQUIRE(player.getSpeed() == Approx(10.0));
    }

    SECTION("stepFrames wrap (loop=true) vs clamp (loop=false)") {
        AnimationPlayer player(10.0, 20.0, 24.0);
        player.setLooping(true);
        player.seekTimeCode(18.0);
        player.stepFrames(5); // 23 -> wraps mod 10 to 13
        REQUIRE(player.getCurrentTimeCode() == Approx(13.0).margin(1e-6));

        player.stepFrames(-6); // 7 -> wraps mod 10 to 17
        REQUIRE(player.getCurrentTimeCode() == Approx(17.0).margin(1e-6));

        player.setLooping(false);
        player.stepFrames(20);
        REQUIRE(player.getCurrentTimeCode() == Approx(20.0));
        player.stepFrames(-50);
        REQUIRE(player.getCurrentTimeCode() == Approx(10.0));
    }

    SECTION("seekNormalized, seekSeconds, reversed range args, and static range") {
        AnimationPlayer player;
        player.setTimeCodeRange(80.0, 20.0, 0.0); // swapped args & invalid fps -> fallback 24 fps
        REQUIRE(player.getStartTimeCode() == Approx(20.0));
        REQUIRE(player.getEndTimeCode() == Approx(80.0));
        REQUIRE(player.getTimeCodesPerSecond() == Approx(24.0));

        player.seekNormalized(0.0);
        REQUIRE(player.getCurrentTimeCode() == Approx(20.0));
        REQUIRE(player.getNormalizedProgress() == Approx(0.0));

        player.seekNormalized(0.25);
        REQUIRE(player.getCurrentTimeCode() == Approx(35.0));
        REQUIRE(player.getNormalizedProgress() == Approx(0.25));

        player.seekNormalized(1.5); // clamps to 1.0
        REQUIRE(player.getCurrentTimeCode() == Approx(80.0));
        REQUIRE(player.getNormalizedProgress() == Approx(1.0));

        player.seekNormalized(-0.5); // clamps to 0.0
        REQUIRE(player.getCurrentTimeCode() == Approx(20.0));

        player.seekSeconds(2.0); // 2s * 24fps = 48
        REQUIRE(player.getCurrentTimeCode() == Approx(48.0));
        REQUIRE(player.getCurrentTimeSeconds() == Approx(2.0));

        // Static range: hasAnimation == false, update is no-op, normalized progress == 0
        player.setTimeCodeRange(5.0, 5.0, 30.0);
        REQUIRE_FALSE(player.hasAnimation());
        player.play();
        REQUIRE(player.update(1.0) == Approx(5.0));
        REQUIRE(player.getNormalizedProgress() == Approx(0.0));
    }
}

TEST_CASE("Scene (Issue #2): getLightRevision() isolation, extended animated light diff & light visibility",
          "[usd][revisions][issue2]") {
    TempFile lightAnimFile("usd_vk_issue2_light_rev.usda",
                           "#usda 1.0\n"
                           "(\n"
                           "    defaultPrim = \"World\"\n"
                           "    startTimeCode = 1\n"
                           "    endTimeCode = 5\n"
                           "    timeCodesPerSecond = 24\n"
                           "    metersPerUnit = 1.0\n"
                           "    upAxis = \"Y\"\n"
                           ")\n"
                           "def Xform \"World\" {\n"
                           "    def Mesh \"Mover\" {\n"
                           "        int[] faceVertexCounts = [4]\n"
                           "        int[] faceVertexIndices = [0, 1, 2, 3]\n"
                           "        point3f[] points = [(-0.5, -0.5, 0), (0.5, -0.5, 0), (0.5, 0.5, 0), (-0.5, 0.5, 0)]\n"
                           "        double3 xformOp:translate.timeSamples = {\n"
                           "            1: (0, 0, 0),\n"
                           "            2: (1, 0, 0),\n"
                           "            3: (1, 0, 0),\n"
                           "            4: (1, 0, 0),\n"
                           "            5: (1, 0, 0),\n"
                           "        }\n"
                           "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                           "    }\n"
                           "    def SphereLight \"AnimLamp\" {\n"
                           "        color3f inputs:color = (1.0, 0.9, 0.8)\n"
                           "        float inputs:radius = 0.2\n"
                           "        float inputs:intensity.timeSamples = {\n"
                           "            1: 2.0,\n"
                           "            2: 2.0,\n"
                           "            3: 8.0,\n"
                           "            4: 8.0,\n"
                           "            5: 8.0,\n"
                           "        }\n"
                           "        bool treatAsPoint.timeSamples = {\n"
                           "            1: false,\n"
                           "            2: false,\n"
                           "            3: false,\n"
                           "            4: true,\n"
                           "            5: true,\n"
                           "        }\n"
                           "        token visibility.timeSamples = {\n"
                           "            1: \"inherited\",\n"
                           "            2: \"inherited\",\n"
                           "            3: \"inherited\",\n"
                           "            4: \"inherited\",\n"
                           "            5: \"invisible\",\n"
                           "        }\n"
                           "    }\n"
                           "}\n");

    Scene scene;
    const uint64_t lightRevInit = scene.getLightRevision();
    usd_vk::SceneLoadOptions opts{};
    opts.initialTimeCode = 1.0;
    REQUIRE(scene.load(lightAnimFile.path, opts));
    REQUIRE(scene.getLightRevision() > lightRevInit);
    REQUIRE(scene.getLightCount() == 1u);
    REQUIRE(scene.getLights()[0].visible);

    // Frame 1 -> 2: ONLY Mover moves, AnimLamp is completely unchanged
    const uint64_t geomRev1 = scene.getGeometryRevision();
    const uint64_t xfRev1 = scene.getTransformRevision();
    const uint64_t lightRev1 = scene.getLightRevision();
    const uint64_t rev1 = scene.getRevision();
    REQUIRE(scene.updateAnimationAtTimeCode(2.0));
    REQUIRE(scene.getGeometryRevision() == geomRev1);
    REQUIRE(scene.getTransformRevision() == xfRev1 + 1u);
    REQUIRE(scene.getLightRevision() == lightRev1); // Unchanged!
    REQUIRE(scene.getRevision() == rev1 + 1u);

    // Flush resting transform velocity before light-only step 2 -> 3
    (void)scene.clearTransformMotionHistory(false);

    // Frame 2 -> 3: ONLY AnimLamp intensity changes (Mover stays still)
    const uint64_t xfRev2 = scene.getTransformRevision();
    const uint64_t lightRev2 = scene.getLightRevision();
    const uint64_t rev2 = scene.getRevision();
    REQUIRE(scene.updateAnimationAtTimeCode(3.0));
    REQUIRE(scene.getGeometryRevision() == geomRev1);
    REQUIRE(scene.getTransformRevision() == xfRev2); // Unchanged on light-only update!
    REQUIRE(scene.getLightRevision() == lightRev2 + 1u);
    REQUIRE(scene.getRevision() == rev2 + 1u);
    REQUIRE(scene.getLights()[0].intensity == Approx(8.0f));

    // Frame 3 -> 4: ONLY AnimLamp treatAsPoint changes
    const uint64_t lightRev3 = scene.getLightRevision();
    const uint64_t xfRev3 = scene.getTransformRevision();
    REQUIRE(scene.updateAnimationAtTimeCode(4.0));
    REQUIRE(scene.getTransformRevision() == xfRev3);
    REQUIRE(scene.getLightRevision() == lightRev3 + 1u);
    REQUIRE(scene.getLights()[0].treatAsPoint);

    // Frame 4 -> 5: ONLY AnimLamp time-sampled visibility changes to invisible
    const uint64_t lightRev4 = scene.getLightRevision();
    const uint64_t xfRev4 = scene.getTransformRevision();
    REQUIRE(scene.updateAnimationAtTimeCode(5.0));
    REQUIRE(scene.getTransformRevision() == xfRev4);
    REQUIRE(scene.getLightRevision() == lightRev4 + 1u);
    REQUIRE_FALSE(scene.getLights()[0].visible);

    // Manual Outliner setPrimVisible on light bumps ONLY m_lightRevision (not m_transformRevision)
    const uint64_t lightRev5 = scene.getLightRevision();
    const uint64_t xfRev5 = scene.getTransformRevision();
    REQUIRE(scene.setPrimVisible("/World/AnimLamp", true));
    REQUIRE(scene.getLights()[0].visible);
    REQUIRE(scene.getLightRevision() == lightRev5 + 1u);
    REQUIRE(scene.getTransformRevision() == xfRev5);

    // clear() bumps lightRevision as well
    const uint64_t lightRevBeforeClear = scene.getLightRevision();
    scene.clear();
    REQUIRE(scene.getLightRevision() > lightRevBeforeClear);
}

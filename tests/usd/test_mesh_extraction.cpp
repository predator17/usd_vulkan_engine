#include <catch2/catch_all.hpp>

#include "scene/scene.hpp"
#include "usd/mesh.hpp"
#include "usd/mesh_extractor.hpp"
#include "usd/stage.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <unordered_map>

using Catch::Approx;
using usd_vk::Mesh;
using usd_vk::MeshData;
using usd_vk::MeshExtractor;
using usd_vk::Scene;
using usd_vk::SubMesh;
using usd_vk::USDStage;

namespace {

std::string dataPath(const std::string& relative) {
    return std::string(TEST_DATA_DIR) + "/" + relative;
}

struct TempUsda {
    std::string path;
    TempUsda(const std::string& filename, const std::string& content)
        : path((std::filesystem::temp_directory_path() / filename).string()) {
        std::ofstream ofs(path);
        ofs << content;
    }
    ~TempUsda() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("Mesh: Container operations, normals, tangents, and bounds", "[usd][mesh]") {
    Mesh mesh;
    REQUIRE(mesh.getVertexCount() == 0);
    REQUIRE(mesh.getIndexCount() == 0);
    REQUIRE_FALSE(mesh.isValid());

    std::vector<glm::vec3> vertices = {{0.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}, {2.0f, 2.0f, 0.0f}, {0.0f, 2.0f, 0.0f}};
    std::vector<uint32_t> indices = {0, 1, 2, 0, 2, 3};
    std::vector<glm::vec2> uvs = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};

    mesh.setVertices(vertices);
    mesh.setIndices(indices);
    mesh.setUVs(uvs);
    mesh.computeNormals();
    mesh.computeTangents();
    mesh.computeBounds();

    REQUIRE(mesh.isValid());
    REQUIRE(mesh.getVertexCount() == 4);
    REQUIRE(mesh.getIndexCount() == 6);
    REQUIRE(mesh.getTriangleCount() == 2);

    // CCW quad in XY plane has +Z normal and +X tangent with handedness +1
    for (size_t i = 0; i < 4; ++i) {
        REQUIRE(mesh.getNormals()[i].z == Approx(1.0f).margin(1e-5f));
        REQUIRE(mesh.getTangents()[i].x == Approx(1.0f).margin(1e-5f));
        REQUIRE(std::abs(mesh.getTangents()[i].w) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::dot(glm::vec3(mesh.getTangents()[i]), mesh.getNormals()[i]) == Approx(0.0f).margin(1e-5f));
    }

    REQUIRE(mesh.getLocalBounds().isValid());
    REQUIRE(mesh.getLocalBounds().getMin().x == Approx(0.0f));
    REQUIRE(mesh.getLocalBounds().getMax().x == Approx(2.0f));
    REQUIRE(mesh.getLocalBounds().getMax().y == Approx(2.0f));

    mesh.setTransform(glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 0.0f, 0.0f)));
    REQUIRE(mesh.getWorldBounds().getMin().x == Approx(10.0f));
    REQUIRE(mesh.getWorldBounds().getMax().x == Approx(12.0f));
}

TEST_CASE("MeshExtractor: N-gon triangulation and leftHanded vs rightHanded orientation", "[usd][mesh]") {
    TempUsda file("usd_vk_test_ngon_orientation.usda",
                  "#usda 1.0\n"
                  "(\n"
                  "    defaultPrim = \"World\"\n"
                  "    metersPerUnit = 1.0\n"
                  "    upAxis = \"Y\"\n"
                  ")\n"
                  "def Xform \"World\" {\n"
                  "    def Mesh \"RightHandedPentagon\" {\n"
                  "        uniform token orientation = \"rightHanded\"\n"
                  "        int[] faceVertexCounts = [5]\n"
                  "        int[] faceVertexIndices = [0, 1, 2, 3, 4]\n"
                  "        point3f[] points = [(0, 0, 0), (2, 0, 0), (2.5, 1.5, 0), (1, 2.5, 0), (-0.5, 1.5, 0)]\n"
                  "    }\n"
                  "    def Mesh \"LeftHandedPentagon\" {\n"
                  "        uniform token orientation = \"leftHanded\"\n"
                  "        int[] faceVertexCounts = [5]\n"
                  "        int[] faceVertexIndices = [0, 1, 2, 3, 4]\n"
                  "        point3f[] points = [(0, 0, 0), (2, 0, 0), (2.5, 1.5, 0), (1, 2.5, 0), (-0.5, 1.5, 0)]\n"
                  "    }\n"
                  "}\n");

    Scene scene;
    REQUIRE(scene.load(file.path));
    REQUIRE(scene.getMeshCount() == 2);

    const MeshData* rh = scene.findMeshByPath("/World/RightHandedPentagon");
    const MeshData* lh = scene.findMeshByPath("/World/LeftHandedPentagon");
    REQUIRE(rh != nullptr);
    REQUIRE(lh != nullptr);

    // Pentagon -> 3 triangles = 9 indices
    REQUIRE(rh->getTriangleCount() == 3);
    REQUIRE(lh->getTriangleCount() == 3);

    // Auto-computed normals reflect flipped winding between rightHanded (+Z) and leftHanded (-Z)
    REQUIRE(rh->normals[0].z == Approx(1.0f).margin(1e-5f));
    REQUIRE(lh->normals[0].z == Approx(-1.0f).margin(1e-5f));
}

TEST_CASE("MeshExtractor: All primvar interpolation modes (constant, uniform, vertex, faceVarying indexed)",
          "[usd][mesh]") {
    // Two adjacent quads sharing edge (1,0,0)-(1,1,0):
    // - faceVarying indexed UVs with seam on shared edge
    // - uniform per-face displayColor (red on face 0, blue on face 1)
    // - faceVarying normals (hard edge tilt)
    TempUsda file("usd_vk_test_primvars.usda",
                  "#usda 1.0\n"
                  "(\n"
                  "    defaultPrim = \"World\"\n"
                  "    metersPerUnit = 1.0\n"
                  "    upAxis = \"Y\"\n"
                  ")\n"
                  "def Xform \"World\" {\n"
                  "    def Mesh \"SplitPrimvarMesh\" {\n"
                  "        int[] faceVertexCounts = [4, 4]\n"
                  "        int[] faceVertexIndices = [0, 1, 2, 3, 1, 4, 5, 2]\n"
                  "        point3f[] points = [(0,0,0), (1,0,0), (1,1,0), (0,1,0), (2,0,0), (2,1,0)]\n"
                  "        normal3f[] normals = [(0,0,1), (0,0,1), (0,0,1), (0,0,1), (0,0.7071068,0.7071068), "
                  "(0,0.7071068,0.7071068), (0,0.7071068,0.7071068), (0,0.7071068,0.7071068)] (\n"
                  "            interpolation = \"faceVarying\"\n"
                  "        )\n"
                  "        texCoord2f[] primvars:st = [(0,0), (0.5,0), (0.5,1), (0,1), (1,0), (1,1)] (\n"
                  "            interpolation = \"faceVarying\"\n"
                  "        )\n"
                  "        int[] primvars:st:indices = [0, 1, 2, 3, 1, 4, 5, 2]\n"
                  "        color3f[] primvars:displayColor = [(1, 0, 0), (0, 0, 1)] (\n"
                  "            interpolation = \"uniform\"\n"
                  "        )\n"
                  "    }\n"
                  "    def Mesh \"ConstantColorMesh\" {\n"
                  "        int[] faceVertexCounts = [3]\n"
                  "        int[] faceVertexIndices = [0, 1, 2]\n"
                  "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                  "        color3f[] primvars:displayColor = [(0.25, 0.5, 0.75)] (\n"
                  "            interpolation = \"constant\"\n"
                  "        )\n"
                  "    }\n"
                  "}\n");

    Scene scene;
    REQUIRE(scene.load(file.path));

    const MeshData* splitMesh = scene.findMeshByPath("/World/SplitPrimvarMesh");
    REQUIRE(splitMesh != nullptr);
    // 6 source points, 2 shared edge vertices split due to distinct uniform colors + faceVarying normals -> 8 vertices
    REQUIRE(splitMesh->getVertexCount() == 8);
    REQUIRE(splitMesh->getTriangleCount() == 4);
    REQUIRE(splitMesh->colors.size() == 8);
    REQUIRE(splitMesh->texCoords.size() == 8);
    REQUIRE(splitMesh->tangents.size() == 8);

    // First quad (triangles 0,1) must be pure red with normal (0,0,1)
    for (size_t k = 0; k < 6; ++k) {
        const uint32_t vIdx = splitMesh->indices[k];
        REQUIRE(splitMesh->colors[vIdx].r == Approx(1.0f));
        REQUIRE(splitMesh->colors[vIdx].b == Approx(0.0f));
        REQUIRE(splitMesh->normals[vIdx].z == Approx(1.0f).margin(1e-5f));
    }
    // Second quad (triangles 2,3) must be pure blue with tilted normal
    for (size_t k = 6; k < 12; ++k) {
        const uint32_t vIdx = splitMesh->indices[k];
        REQUIRE(splitMesh->colors[vIdx].r == Approx(0.0f));
        REQUIRE(splitMesh->colors[vIdx].b == Approx(1.0f));
        REQUIRE(splitMesh->normals[vIdx].y == Approx(0.7071068f).margin(1e-4f));
    }

    const MeshData* constMesh = scene.findMeshByPath("/World/ConstantColorMesh");
    REQUIRE(constMesh != nullptr);
    REQUIRE(constMesh->getVertexCount() == 3);
    REQUIRE(constMesh->colors.size() == 3);
    for (const auto& c : constMesh->colors) {
        REQUIRE(c.r == Approx(0.25f));
        REQUIRE(c.g == Approx(0.5f));
        REQUIRE(c.b == Approx(0.75f));
    }
}

TEST_CASE("Scene: Spinning cube & Cornell Box geometry extraction", "[usd][mesh][tier1]") {
    Scene scene;

    SECTION("data/scenes/spinning_cube.usda") {
        REQUIRE(scene.load(dataPath("scenes/spinning_cube.usda")));
        REQUIRE(scene.getMeshCount() == 1);
        const MeshData* cube = scene.findMeshByPath("/Root/SpinningCubeXform/SpinningCube");
        REQUIRE(cube != nullptr);
        REQUIRE(cube->getVertexCount() == 24);
        REQUIRE(cube->getTriangleCount() == 12);
        REQUIRE(cube->normals.size() == 24);
        REQUIRE(cube->tangents.size() == 24);
        REQUIRE(cube->texCoords.size() == 24);
        REQUIRE(cube->localBounds.getMin().x == Approx(-0.5f));
        REQUIRE(cube->localBounds.getMax().x == Approx(0.5f));
    }

    SECTION("data/scenes/01_cornell_box_gi.usda") {
        REQUIRE(scene.load(dataPath("scenes/01_cornell_box_gi.usda")));
        // 10 concrete meshes; class Mesh "_CornellSphere" must NOT be extracted
        REQUIRE(scene.getMeshCount() == 10);
        REQUIRE(scene.findMeshByPath("/_CornellSphere") == nullptr);

        const MeshData* emissiveStrip = scene.findMeshByPath("/World/Geometry/EmissiveSideStrip");
        REQUIRE(emissiveStrip != nullptr);
        REQUIRE(emissiveStrip->isEmissive);

        const MeshData* diffSphere = scene.findMeshByPath("/World/Geometry/DiffuseSphere");
        const MeshData* chromeSphere = scene.findMeshByPath("/World/Geometry/ChromeSphere");
        REQUIRE(diffSphere != nullptr);
        REQUIRE(chromeSphere != nullptr);
        REQUIRE(diffSphere->getTriangleCount() == 360);
        REQUIRE(chromeSphere->getTriangleCount() == 360);
        REQUIRE_FALSE(diffSphere->isEmissive);
    }
}

TEST_CASE("Scene: 04_usd_composition_instancing — PointInstancer, Scenegraph Instancing, GeomSubsets, LOD variants & "
          "Payloads",
          "[usd][mesh][instancing][tier1]") {
    const std::string scene04 = dataPath("scenes/04_usd_composition_instancing.usda");

    SECTION("Payloads LoadNone vs LoadAll toggle") {
        Scene scene;
        REQUIRE(scene.load(scene04, false));
        REQUIRE_FALSE(scene.arePayloadsLoaded());
        REQUIRE(scene.findMeshByPath("/World/PayloadedHero/Ornament") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/ReferencedHero/Ornament") != nullptr);

        const uint64_t revBefore = scene.getRevision();
        REQUIRE(scene.setPayloadsLoaded(true));
        REQUIRE(scene.arePayloadsLoaded());
        REQUIRE(scene.getRevision() > revBefore);
        REQUIRE(scene.findMeshByPath("/World/PayloadedHero/Ornament") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/PayloadedHero/PedestalBase") != nullptr);
    }

    SECTION("LOD variant switching (512 tris high vs 48 tris low)") {
        Scene scene;
        REQUIRE(scene.load(scene04, true));

        const MeshData* ornamentHigh = scene.findMeshByPath("/World/ReferencedHero/Ornament");
        REQUIRE(ornamentHigh != nullptr);
        REQUIRE(ornamentHigh->getTriangleCount() == 512);

        const uint64_t revBefore = scene.getGeometryRevision();
        REQUIRE(scene.setVariantSelection("/World/ReferencedHero", "lodVariant", "low"));
        REQUIRE(scene.getGeometryRevision() > revBefore);

        const MeshData* ornamentLow = scene.findMeshByPath("/World/ReferencedHero/Ornament");
        REQUIRE(ornamentLow != nullptr);
        REQUIRE(ornamentLow->getTriangleCount() == 48);
    }

    SECTION("UsdGeomSubset per-face material bindings on PedestalBase") {
        Scene scene;
        REQUIRE(scene.load(scene04, true));

        const MeshData* pedestal = scene.findMeshByPath("/World/ReferencedHero/PedestalBase");
        REQUIRE(pedestal != nullptr);
        REQUIRE(pedestal->getTriangleCount() == 24);
        REQUIRE(pedestal->subMeshes.size() == 2);

        uint32_t coveredIndices = 0;
        bool hasBodySubset = false;
        bool hasTrimSubset = false;
        for (const auto& sm : pedestal->subMeshes) {
            REQUIRE(sm.indexOffset == coveredIndices);
            REQUIRE(sm.indexCount == 36); // 6 quads = 12 tris = 36 indices each
            REQUIRE(sm.materialIndex >= 0);
            coveredIndices += sm.indexCount;
            if (sm.name == "BodySubset") {
                hasBodySubset = true;
                REQUIRE(sm.materialPath.find("LocalCeramic") != std::string::npos);
            } else if (sm.name == "TrimSubset") {
                hasTrimSubset = true;
                REQUIRE(sm.materialPath.find("LocalTrim") != std::string::npos);
            }
        }
        REQUIRE(hasBodySubset);
        REQUIRE(hasTrimSubset);
        REQUIRE(coveredIndices == pedestal->getIndexCount());
    }

    SECTION("Native USD scenegraph instancing shares prototypes across Inst_0..Inst_3") {
        Scene scene;
        REQUIRE(scene.load(scene04, true));

        std::set<int32_t> pedestalProtoIds;
        std::set<int32_t> ornamentProtoIds;
        const float expectedX[4] = {-4.5f, -1.5f, 1.5f, 4.5f};

        for (int i = 0; i < 4; ++i) {
            const std::string base = "/World/ScenegraphInstances/Inst_" + std::to_string(i);
            const MeshData* ped = scene.findMeshByPath(base + "/PedestalBase");
            const MeshData* orn = scene.findMeshByPath(base + "/Ornament");
            REQUIRE(ped != nullptr);
            REQUIRE(orn != nullptr);
            REQUIRE(ped->isInstance);
            REQUIRE_FALSE(ped->isPointInstance);
            REQUIRE(orn->isInstance);
            REQUIRE_FALSE(orn->isPointInstance);

            pedestalProtoIds.insert(ped->prototypeId);
            ornamentProtoIds.insert(orn->prototypeId);

            // P0-2: Instanced MeshData must share prototype geometry without duplicating CPU buffers
            REQUIRE(ped->vertices.empty());
            REQUIRE(ped->indices.empty());
            REQUIRE(ped->prototype != nullptr);
            REQUIRE(ped->isValid());
            REQUIRE(ped->getVertexCount() ==
                    scene.getPrototypes()[static_cast<size_t>(ped->prototypeId)].getVertexCount());
            REQUIRE(ped->getTriangleCount() > 0u);

            REQUIRE(ped->translation.x == Approx(expectedX[i]).margin(1e-5f));
            REQUIRE(ped->translation.z == Approx(-4.5f).margin(1e-5f));
            REQUIRE(orn->translation.x == Approx(expectedX[i]).margin(1e-5f));
            REQUIRE(orn->translation.y == Approx(1.16f).margin(1e-5f));
            REQUIRE(orn->translation.z == Approx(-4.5f).margin(1e-5f));
        }

        // All 4 scenegraph instances share 1 prototype for PedestalBase and 1 for Ornament
        REQUIRE(pedestalProtoIds.size() == 1);
        REQUIRE(ornamentProtoIds.size() == 1);
    }

    SECTION("UsdGeomPointInstancer yields exactly 98 visible instances across 2 prototypes honoring invisibleIds") {
        Scene scene;
        REQUIRE(scene.load(scene04, true));

        // Ensure raw prototype prims under InstancedField/Prototypes were NOT leaked as standalone meshes
        REQUIRE(scene.findMeshByPath("/World/InstancedField/Prototypes/Pillar") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/InstancedField/Prototypes/Orb") == nullptr);

        size_t visiblePointInstances = 0;
        std::unordered_map<int32_t, size_t> countByProto;
        std::set<int32_t> seenInstanceIndices;

        for (const auto& mesh : scene.getMeshes()) {
            if (!mesh.isPointInstance) {
                continue;
            }
            ++visiblePointInstances;
            countByProto[mesh.prototypeId]++;
            seenInstanceIndices.insert(mesh.instanceIndex);
        }

        // 100 authored instances - 2 invisibleIds [0, 99] = 98 visible instances
        REQUIRE(visiblePointInstances == 98);
        REQUIRE(countByProto.size() == 2);
        REQUIRE(seenInstanceIndices.count(0) == 0);
        REQUIRE(seenInstanceIndices.count(99) == 0);
        REQUIRE(seenInstanceIndices.count(1) == 1);
        REQUIRE(seenInstanceIndices.count(98) == 1);

        // 48 visible Pillars (idx 0 and 99 are both protoIndex 0) + 50 visible Orbs
        std::set<size_t> counts;
        for (const auto& [protoId, cnt] : countByProto) {
            counts.insert(cnt);
        }
        REQUIRE(counts == std::set<size_t>{48, 50});
    }
}

TEST_CASE("Scene: Clean state reset across reloads (Scene 01 -> Scene 02 -> Scene 03 -> invalid)",
          "[usd][mesh][tier1]") {
    Scene scene;

    REQUIRE(scene.load(dataPath("scenes/01_cornell_box_gi.usda")));
    REQUIRE(scene.getMeshCount() == 10);
    const uint64_t rev1 = scene.getRevision();

    // Scene 02 has 48 spheres + 6 grazing tiles + 1 checkerboard backdrop = 55 meshes
    REQUIRE(scene.load(dataPath("scenes/02_openpbr_calibration_matrix.usda")));
    REQUIRE(scene.getMeshCount() == 55);
    REQUIRE(scene.getRevision() > rev1);
    REQUIRE(scene.findMeshByPath("/World/Geometry/Floor") == nullptr);
    REQUIRE(scene.findMeshByPath("/World/MatrixSpheres/Sphere_R7_C5") != nullptr);
    REQUIRE(scene.getBounds().isValid());

    const uint64_t rev2 = scene.getRevision();
    REQUIRE(scene.load(dataPath("scenes/03_materialx_nodegraph_showcase.usda")));
    REQUIRE(scene.getMeshCount() == 13); // StudioFloor + 4 pedestals * (Plinth + HeroCube + HeroSphere)
    REQUIRE(scene.getRevision() > rev2);
    REQUIRE(scene.findMeshByPath("/World/MatrixSpheres/Sphere_R7_C5") == nullptr);

    // Loading a nonexistent path resets the scene cleanly
    REQUIRE_FALSE(scene.load("/nonexistent/does_not_exist.usda"));
    REQUIRE_FALSE(scene.isLoaded());
    REQUIRE(scene.getMeshCount() == 0);
}

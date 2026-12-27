#include <catch2/catch_all.hpp>

#include "animation/player.hpp"
#include "scene/scene.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using Catch::Approx;
using usd_vk::AnimationPlayer;
using usd_vk::LightType;
using usd_vk::MeshData;
using usd_vk::Scene;
using usd_vk::SceneCamera;
using usd_vk::SceneLight;
using usd_vk::SkelInfo;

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

void requireMat4Near(const glm::mat4& actual, const glm::mat4& expected, float tol = 1e-5f) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            INFO("Matrix element [" << col << "][" << row << "]");
            REQUIRE(actual[col][row] == Approx(expected[col][row]).margin(tol));
        }
    }
}

// Analytical 3-level hierarchy for /World/OrbitRig/Arm/Spinner in Scene 04
glm::mat4 expectedOrbitRigSpinnerTransform(double frame) {
    // 1. OrbitRig: translate interpolates (-2,0.5,-2.5) -> (2,0.5,-2.5) at f=60 -> (-2,0.5,-2.5) at f=120
    //              rotateY interpolates 0 -> 360 linearly across 0..120 (3 deg/frame)
    const float t01 = (frame <= 60.0) ? static_cast<float>(frame / 60.0) : static_cast<float>((120.0 - frame) / 60.0);

    const glm::vec3 rigTrans(-2.0f + 4.0f * t01, 0.5f, -2.5f);
    const float rigRotYDeg = static_cast<float>(frame * 3.0);
    const glm::mat4 mRig = glm::translate(glm::mat4(1.0f), rigTrans) *
                           glm::rotate(glm::mat4(1.0f), glm::radians(rigRotYDeg), glm::vec3(0.0f, 1.0f, 0.0f));

    // 2. Arm: translate (1.5, 0.5, 0), rotateZ interpolates -30 -> +30 -> -30
    const float armRotZDeg = -30.0f + 60.0f * t01;
    const glm::mat4 mArm = glm::translate(glm::mat4(1.0f), glm::vec3(1.5f, 0.5f, 0.0f)) *
                           glm::rotate(glm::mat4(1.0f), glm::radians(armRotZDeg), glm::vec3(0.0f, 0.0f, 1.0f));

    // 3. Spinner: translate (0, 0.25, 0), rotateXYZ (0, 45, 0), scale 0.8 -> 1.2 -> 0.8
    const float s = 0.8f + 0.4f * t01;
    const glm::mat4 mSpinner = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.25f, 0.0f)) *
                               glm::rotate(glm::mat4(1.0f), glm::radians(45.0f), glm::vec3(0.0f, 1.0f, 0.0f)) *
                               glm::scale(glm::mat4(1.0f), glm::vec3(s, s, s));

    return mRig * mArm * mSpinner;
}

} // namespace

TEST_CASE("Transform extraction: Analytical 3-level OrbitRig world transforms (<= 1e-5)", "[usd][transform][tier1]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/04_usd_composition_instancing.usda")));

    const double testFrames[] = {0.0, 15.0, 30.0, 45.0, 60.0, 90.0, 120.0};
    for (double f : testFrames) {
        scene.updateAnimationAtTimeCode(f);
        const MeshData* spinner = scene.findMeshByPath("/World/OrbitRig/Arm/Spinner");
        REQUIRE(spinner != nullptr);

        const glm::mat4 expected = expectedOrbitRigSpinnerTransform(f);
        requireMat4Near(spinner->transform, expected, 1e-5f);

        // Also check a non-origin local point transforms identically
        const glm::vec3 localPt(0.22f, -0.15f, 0.11f);
        const glm::vec3 actualWorld = glm::vec3(spinner->transform * glm::vec4(localPt, 1.0f));
        const glm::vec3 expectedWorld = glm::vec3(expected * glm::vec4(localPt, 1.0f));
        REQUIRE(glm::length(actualWorld - expectedWorld) <= 1e-5f);
    }

    // Verify revision counter tracks animated transform updates
    const uint64_t revBefore = scene.getTransformRevision();
    scene.updateAnimation(1.25); // 1.25s * 24fps = frame 30 (was at frame 120)
    REQUIRE(scene.getTransformRevision() > revBefore);
    const MeshData* spinnerAt30 = scene.findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerAt30 != nullptr);
    requireMat4Near(spinnerAt30->transform, expectedOrbitRigSpinnerTransform(30.0), 1e-5f);
}

TEST_CASE("Transform extraction: Spinning cube and Scene 05 dynamic beacon & shutter", "[usd][transform][tier1]") {
    SECTION("data/scenes/spinning_cube.usda rotation animation") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/spinning_cube.usda")));

        scene.updateAnimationAtTimeCode(25.0); // 90 deg around Y
        const MeshData* cube = scene.findMeshByPath("/Root/SpinningCubeXform/SpinningCube");
        REQUIRE(cube != nullptr);
        const glm::mat4 expected90 = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        requireMat4Near(cube->transform, expected90, 1e-5f);

        scene.updateAnimation(50.0 / 24.0); // 180 deg around Y
        const glm::mat4 expected180 = glm::rotate(glm::mat4(1.0f), glm::radians(180.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        requireMat4Near(cube->transform, expected180, 1e-5f);
    }

    SECTION("data/scenes/05_lumen_gi_alcove_corridor.usda MovingBeacon and WindowShutter") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/05_lumen_gi_alcove_corridor.usda")));

        // Frame 0: beacon at (2.0, 1.6, 0.9), shutter at -90 deg around pivot (1.5, 1.7, 4.08)
        scene.updateAnimationAtTimeCode(0.0);
        const MeshData* beacon = scene.findMeshByPath("/World/Dynamic/MovingBeacon");
        const MeshData* shutter = scene.findMeshByPath("/World/Dynamic/WindowShutterPivot/WindowShutter");
        REQUIRE(beacon != nullptr);
        REQUIRE(shutter != nullptr);
        REQUIRE(beacon->translation.x == Approx(2.0f).margin(1e-5f));
        REQUIRE(beacon->translation.y == Approx(1.6f).margin(1e-5f));
        REQUIRE(beacon->translation.z == Approx(0.9f).margin(1e-5f));

        // Frame 60: beacon reaches (8.5, 1.6, 0.9)
        scene.updateAnimationAtTimeCode(60.0);
        beacon = scene.findMeshByPath("/World/Dynamic/MovingBeacon");
        REQUIRE(beacon->translation.x == Approx(8.5f).margin(1e-5f));

        // Frame 96: shutter closes to rotateY = 0 deg
        scene.updateAnimationAtTimeCode(96.0);
        shutter = scene.findMeshByPath("/World/Dynamic/WindowShutterPivot/WindowShutter");
        const glm::mat4 expectedClosed = glm::translate(glm::mat4(1.0f), glm::vec3(1.5f, 1.7f, 4.08f));
        requireMat4Near(shutter->transform, expectedClosed, 1e-5f);
    }
}

TEST_CASE("Transform extraction: Z-up and metersPerUnit canonical conversion", "[usd][transform]") {
    TempUsda zupFile("usd_vk_test_zup_cm.usda", "#usda 1.0\n"
                                                "(\n"
                                                "    defaultPrim = \"World\"\n"
                                                "    metersPerUnit = 0.01\n"
                                                "    upAxis = \"Z\"\n"
                                                ")\n"
                                                "def Xform \"World\" {\n"
                                                "    def Mesh \"Block\" {\n"
                                                "        int[] faceVertexCounts = [3]\n"
                                                "        int[] faceVertexIndices = [0, 1, 2]\n"
                                                "        point3f[] points = [(0, 0, 0), (100, 0, 0), (0, 0, 100)]\n"
                                                "        float3 xformOp:translate = (100, 200, 300)\n"
                                                "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                                                "    }\n"
                                                "}\n");

    Scene scene;
    REQUIRE(scene.load(zupFile.path));
    const MeshData* block = scene.findMeshByPath("/World/Block");
    REQUIRE(block != nullptr);

    // (100, 200, 300) cm -> (1, 2, 3) m in Z-up -> R_x(-90) -> (1, 3, -2) m in Y-up
    REQUIRE(block->translation.x == Approx(1.0f).margin(1e-5f));
    REQUIRE(block->translation.y == Approx(3.0f).margin(1e-5f));
    REQUIRE(block->translation.z == Approx(-2.0f).margin(1e-5f));
}

TEST_CASE("Scene: UsdLux lights and UsdGeomCamera extraction", "[usd][lights][camera][tier1]") {
    SECTION("Scene 01 Cornell Box RectLight & MainCamera") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/01_cornell_box_gi.usda")));

        REQUIRE(scene.getLightCount() == 1);
        const SceneLight* ceilLight = scene.findLightByPath("/World/Lights/CeilingRectLight");
        REQUIRE(ceilLight != nullptr);
        REQUIRE(ceilLight->type == LightType::Rect);
        REQUIRE(ceilLight->width == Approx(0.65f).margin(1e-5f));
        REQUIRE(ceilLight->height == Approx(0.65f).margin(1e-5f));
        REQUIRE(ceilLight->intensity == Approx(15.0f).margin(1e-5f));
        REQUIRE(ceilLight->color.r == Approx(1.0f));
        REQUIRE(ceilLight->color.g == Approx(0.94f));
        REQUIRE(ceilLight->color.b == Approx(0.86f));
        REQUIRE_FALSE(ceilLight->normalize);
        REQUIRE(ceilLight->position.y == Approx(1.98f).margin(1e-5f));
        // rotateX = -90 points local -Z straight down along -Y
        REQUIRE(ceilLight->direction.x == Approx(0.0f).margin(1e-5f));
        REQUIRE(ceilLight->direction.y == Approx(-1.0f).margin(1e-5f));
        REQUIRE(ceilLight->direction.z == Approx(0.0f).margin(1e-5f));

        REQUIRE(scene.getCameraCount() == 1);
        const SceneCamera* cam = scene.findCameraByPath("/World/MainCamera");
        REQUIRE(cam != nullptr);
        REQUIRE(cam->position.x == Approx(0.0f).margin(1e-5f));
        REQUIRE(cam->position.y == Approx(1.0f).margin(1e-5f));
        REQUIRE(cam->position.z == Approx(3.6f).margin(1e-5f));
        REQUIRE(cam->forward.z == Approx(-1.0f).margin(1e-5f));
        REQUIRE(cam->focalLength == Approx(35.0f));
        REQUIRE(cam->horizontalAperture == Approx(24.0f));
        REQUIRE(cam->verticalAperture > 0.0f);
        const float expectedMainFovY =
            glm::degrees(2.0f * std::atan(cam->verticalAperture / (2.0f * cam->focalLength)));
        const float expectedMainFovX =
            glm::degrees(2.0f * std::atan(cam->horizontalAperture / (2.0f * cam->focalLength)));
        REQUIRE(cam->fovYDegrees == Approx(expectedMainFovY).margin(0.05f));
        REQUIRE(cam->fovXDegrees == Approx(expectedMainFovX).margin(0.05f));
        REQUIRE(cam->nearClip == Approx(0.05f));
        REQUIRE(cam->farClip == Approx(100.0f));
    }

    SECTION("Exact UsdGeomCamera fovY, fovX, verticalAperture & roll for landscape and portrait filmbacks") {
        TempUsda camUsda("usd_vk_test_camera_fovy.usda",
                         "#usda 1.0\n"
                         "(\n"
                         "    defaultPrim = \"World\"\n"
                         "    metersPerUnit = 1.0\n"
                         "    upAxis = \"Y\"\n"
                         ")\n"
                         "def Xform \"World\" {\n"
                         "    def Camera \"Landscape3x2\" {\n"
                         "        float focalLength = 24.14\n"
                         "        float horizontalAperture = 36.0\n"
                         "        float verticalAperture = 24.0\n"
                         "        float2 clippingRange = (0.1, 500.0)\n"
                         "        double3 xformOp:translate = (0, 1.5, 4.0)\n"
                         "        float3 xformOp:rotateXYZ = (0, 0, 0.8)\n"
                         "        uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateXYZ\"]\n"
                         "    }\n"
                         "    def Camera \"Landscape16x9\" {\n"
                         "        float focalLength = 24.14\n"
                         "        float horizontalAperture = 36.0\n"
                         "        float verticalAperture = 20.25\n"
                         "        float2 clippingRange = (0.05, 1000.0)\n"
                         "    }\n"
                         "    def Camera \"PortraitCam\" {\n"
                         "        float focalLength = 35.0\n"
                         "        float horizontalAperture = 20.0\n"
                         "        float verticalAperture = 36.0\n"
                         "        float2 clippingRange = (0.1, 200.0)\n"
                         "    }\n"
                         "}\n");

        Scene scene;
        REQUIRE(scene.load(camUsda.path));
        REQUIRE(scene.getCameraCount() == 3);

        // 1. Landscape 3:2 (36x24mm, f=24.14mm -> fovY = 52.87 deg, fovX = 73.40 deg) + 0.8 deg roll
        const SceneCamera* land32 = scene.findCameraByPath("/World/Landscape3x2");
        REQUIRE(land32 != nullptr);
        REQUIRE(land32->horizontalAperture == Approx(36.0f).margin(1e-4f));
        REQUIRE(land32->verticalAperture == Approx(24.0f).margin(1e-4f));
        const float exp32FovY = glm::degrees(2.0f * std::atan(24.0f / (2.0f * 24.14f)));
        const float exp32FovX = glm::degrees(2.0f * std::atan(36.0f / (2.0f * 24.14f)));
        REQUIRE(exp32FovY == Approx(52.87f).margin(0.05f));
        REQUIRE(land32->fovYDegrees == Approx(exp32FovY).margin(0.02f));
        REQUIRE(land32->fovXDegrees == Approx(exp32FovX).margin(0.02f));
        REQUIRE(land32->fovYDegrees < land32->fovXDegrees);
        // Roll of +0.8 deg around +Z rotates local +Y to (-sin(0.8 deg), cos(0.8 deg), 0)
        const float rollRad = glm::radians(0.8f);
        REQUIRE(land32->up.x == Approx(-std::sin(rollRad)).margin(1e-4f));
        REQUIRE(land32->up.y == Approx(std::cos(rollRad)).margin(1e-4f));

        // 2. Landscape 16:9 (36x20.25mm, f=24.14mm -> fovY = 45.51 deg)
        const SceneCamera* land169 = scene.findCameraByPath("/World/Landscape16x9");
        REQUIRE(land169 != nullptr);
        REQUIRE(land169->verticalAperture == Approx(20.25f).margin(1e-4f));
        const float exp169FovY = glm::degrees(2.0f * std::atan(20.25f / (2.0f * 24.14f)));
        REQUIRE(land169->fovYDegrees == Approx(exp169FovY).margin(0.02f));
        REQUIRE(land169->fovXDegrees == Approx(exp32FovX).margin(0.02f));

        // 3. Portrait (20x36mm, f=35mm -> fovY = 54.43 deg > fovX = 31.89 deg)
        const SceneCamera* portrait = scene.findCameraByPath("/World/PortraitCam");
        REQUIRE(portrait != nullptr);
        REQUIRE(portrait->horizontalAperture == Approx(20.0f).margin(1e-4f));
        REQUIRE(portrait->verticalAperture == Approx(36.0f).margin(1e-4f));
        const float expPortFovY = glm::degrees(2.0f * std::atan(36.0f / (2.0f * 35.0f)));
        const float expPortFovX = glm::degrees(2.0f * std::atan(20.0f / (2.0f * 35.0f)));
        REQUIRE(portrait->fovYDegrees == Approx(expPortFovY).margin(0.02f));
        REQUIRE(portrait->fovXDegrees == Approx(expPortFovX).margin(0.02f));
        REQUIRE(portrait->fovYDegrees > portrait->fovXDegrees);
    }

    SECTION("Scene 05 Alcove Corridor lights & 3 cameras") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/05_lumen_gi_alcove_corridor.usda")));

        REQUIRE(scene.getLightCount() == 2);
        const SceneLight* sun = scene.findLightByPath("/World/Lights/SunLight");
        const SceneLight* sky = scene.findLightByPath("/World/Lights/SkyDome");
        REQUIRE(sun != nullptr);
        REQUIRE(sky != nullptr);
        REQUIRE(sun->type == LightType::Distant);
        REQUIRE(sun->intensity == Approx(40.0f));
        REQUIRE(sun->angle == Approx(0.53f));
        REQUIRE(sky->type == LightType::Dome);
        REQUIRE(sky->intensity == Approx(1.2f));

        REQUIRE(scene.getCameraCount() == 3);
        const SceneCamera* alcoveCam = scene.findCameraByPath("/World/Cameras/Cam_AlcoveIndirect");
        REQUIRE(alcoveCam != nullptr);
        REQUIRE(alcoveCam->position.x == Approx(6.2f).margin(1e-5f));
        REQUIRE(alcoveCam->position.y == Approx(1.6f).margin(1e-5f));
        REQUIRE(alcoveCam->position.z == Approx(1.2f).margin(1e-5f));
        // rotateY = -90 rotates local -Z to +X
        REQUIRE(alcoveCam->forward.x == Approx(1.0f).margin(1e-5f));
        REQUIRE(alcoveCam->forward.z == Approx(0.0f).margin(1e-5f));
        REQUIRE(scene.findCameraByPath("/World/Cameras/Cam_CorridorOverview") != nullptr);
        REQUIRE(scene.findCameraByPath("/World/Cameras/Cam_SealedChamber") != nullptr);
    }

    SECTION("All UsdLux light types including SphereLight, DiskLight, DomeLight texture & exposure") {
        TempUsda lightsFile("usd_vk_test_all_lights.usda",
                            "#usda 1.0\n"
                            "(\n"
                            "    defaultPrim = \"World\"\n"
                            "    metersPerUnit = 1.0\n"
                            "    upAxis = \"Y\"\n"
                            ")\n"
                            "def Xform \"World\" {\n"
                            "    def SphereLight \"OrbLight\" {\n"
                            "        color3f inputs:color = (1, 0.5, 0.25)\n"
                            "        float inputs:intensity = 10\n"
                            "        float inputs:exposure = 2\n"
                            "        float inputs:radius = 0.35\n"
                            "        bool inputs:normalize = true\n"
                            "        float3 xformOp:translate = (1, 2, 3)\n"
                            "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                            "    }\n"
                            "    def DiskLight \"SpotDisk\" {\n"
                            "        float inputs:intensity = 5\n"
                            "        float inputs:radius = 0.8\n"
                            "    }\n"
                            "    def DomeLight \"EnvDome\" {\n"
                            "        float inputs:intensity = 1.5\n"
                            "        asset inputs:texture:file = @./studio_env.exr@\n"
                            "    }\n"
                            "}\n");

        Scene scene;
        REQUIRE(scene.load(lightsFile.path));
        REQUIRE(scene.getLightCount() == 3);

        const SceneLight* sphere = scene.findLightByPath("/World/OrbLight");
        REQUIRE(sphere != nullptr);
        REQUIRE(sphere->type == LightType::Sphere);
        REQUIRE(sphere->radius == Approx(0.35f));
        REQUIRE(sphere->exposure == Approx(2.0f));
        REQUIRE(sphere->normalize == true);
        REQUIRE(sphere->getEffectiveIntensity() == Approx(40.0f)); // 10 * 2^2
        REQUIRE(sphere->position.x == Approx(1.0f));
        REQUIRE(sphere->position.y == Approx(2.0f));
        REQUIRE(sphere->position.z == Approx(3.0f));

        const SceneLight* disk = scene.findLightByPath("/World/SpotDisk");
        REQUIRE(disk != nullptr);
        REQUIRE(disk->type == LightType::Disk);
        REQUIRE(disk->radius == Approx(0.8f));

        const SceneLight* dome = scene.findLightByPath("/World/EnvDome");
        REQUIRE(dome != nullptr);
        REQUIRE(dome->type == LightType::Dome);
        REQUIRE(dome->texturePath.find("studio_env.exr") != std::string::npos);
    }
}

TEST_CASE("Scene: UsdSkel 19-joint walk_cycle.usda query and skinning deformation", "[usd][skel][transform]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/walk_cycle.usda")));

    REQUIRE(scene.getSkeletonCount() == 1);
    const SkelInfo& skel = scene.getSkeletons()[0];
    REQUIRE(skel.jointNames.size() == 19);
    REQUIRE(skel.jointNames[0] == "Hips");
    REQUIRE(skel.hasAnimation);
    REQUIRE(skel.jointWorldTransforms.size() == 19);

    // At frame 0, Hips is at y = 0.95
    REQUIRE(skel.jointWorldTransforms[0][3][1] == Approx(0.95f).margin(1e-4f));

    const MeshData* body = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
    REQUIRE(body != nullptr);
    REQUIRE(body->isSkinned);
    const std::vector<glm::vec3> vertsAt0 = body->vertices;

    // Advance to frame 6: Hips rises to y = 0.99 and limbs swing
    const uint64_t geomRevBefore = scene.getGeometryRevision();
    scene.updateAnimationAtTimeCode(6.0);
    REQUIRE(scene.getGeometryRevision() > geomRevBefore);
    REQUIRE(scene.getSkeletons()[0].jointWorldTransforms[0][3][1] == Approx(0.99f).margin(1e-4f));

    body = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
    float maxVertDelta = 0.0f;
    for (size_t i = 0; i < vertsAt0.size(); ++i) {
        maxVertDelta = std::max(maxVertDelta, glm::length(body->vertices[i] - vertsAt0[i]));
    }
    REQUIRE(maxVertDelta > 0.03f);

    // Scrubbing back to frame 0 restores exact frame-0 pose with zero drift
    scene.updateAnimationAtTimeCode(0.0);
    body = scene.findMeshByPath("/WalkCharacter/HumanoidBody");
    float maxReturnError = 0.0f;
    for (size_t i = 0; i < vertsAt0.size(); ++i) {
        maxReturnError = std::max(maxReturnError, glm::length(body->vertices[i] - vertsAt0[i]));
    }
    REQUIRE(maxReturnError <= 1e-5f);
}

TEST_CASE("Transform extraction: Animated PointInstancer with invisibleIds (no explicit ids)",
          "[usd][transform][instancing]") {
    TempUsda animPI("usd_vk_test_anim_point_instancer.usda",
                    "#usda 1.0\n"
                    "(\n"
                    "    defaultPrim = \"World\"\n"
                    "    startTimeCode = 0\n"
                    "    endTimeCode = 10\n"
                    "    timeCodesPerSecond = 24\n"
                    "    metersPerUnit = 1.0\n"
                    "    upAxis = \"Y\"\n"
                    ")\n"
                    "def Xform \"World\" {\n"
                    "    def PointInstancer \"Particles\" {\n"
                    "        int[] protoIndices = [0, 0, 0]\n"
                    "        int64[] invisibleIds = [1]\n"
                    "        point3f[] positions.timeSamples = {\n"
                    "            0: [(0, 0, 0), (1, 0, 0), (2, 0, 0)],\n"
                    "            10: [(0, 5, 0), (1, 5, 0), (2, 10, 0)]\n"
                    "        }\n"
                    "        rel prototypes = [</World/Particles/Protos/Tri>]\n"
                    "        def Scope \"Protos\" {\n"
                    "            def Mesh \"Tri\" {\n"
                    "                int[] faceVertexCounts = [3]\n"
                    "                int[] faceVertexIndices = [0, 1, 2]\n"
                    "                point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                    "            }\n"
                    "        }\n"
                    "    }\n"
                    "}\n");

    Scene scene;
    REQUIRE(scene.load(animPI.path));
    // 3 authored instances - 1 invisibleId (index 1, without explicit ids array) = 2 visible instances
    REQUIRE(scene.getMeshCount() == 2);
    REQUIRE(scene.findMeshByPath("/World/Particles[0]/Tri") != nullptr);
    REQUIRE(scene.findMeshByPath("/World/Particles[1]/Tri") == nullptr);
    REQUIRE(scene.findMeshByPath("/World/Particles[2]/Tri") != nullptr);

    REQUIRE(scene.findMeshByPath("/World/Particles[2]/Tri")->translation.y == Approx(0.0f).margin(1e-5f));

    scene.updateAnimationAtTimeCode(10.0);
    REQUIRE(scene.findMeshByPath("/World/Particles[0]/Tri")->translation.y == Approx(5.0f).margin(1e-5f));
    REQUIRE(scene.findMeshByPath("/World/Particles[2]/Tri")->translation.y == Approx(10.0f).margin(1e-5f));
}

TEST_CASE("AnimationPlayer: Playback, seek, speed, looping, and timecode mapping", "[usd][animation]") {
    AnimationPlayer player(0.0, 120.0, 24.0);

    REQUIRE(player.hasAnimation());
    REQUIRE(player.isPaused());
    REQUIRE(player.getDurationSeconds() == Approx(5.0));
    REQUIRE(player.timeCodeToSeconds(24.0) == Approx(1.0));
    REQUIRE(player.secondsToTimeCode(2.5) == Approx(60.0));

    // Paused update does not advance
    REQUIRE(player.update(1.0) == Approx(0.0));

    // Play forward at 1x speed
    player.play();
    REQUIRE(player.isPlaying());
    REQUIRE(player.update(1.0) == Approx(24.0));
    REQUIRE(player.getCurrentTimeSeconds() == Approx(1.0));
    REQUIRE(player.getNormalizedProgress() == Approx(0.2));

    // Loop wrap at 2x speed
    player.setSpeed(2.0);
    player.setLooping(true);
    REQUIRE(player.update(2.5) == Approx(24.0).margin(1e-6)); // 24 + 2.5*24*2 = 144 -> wraps mod 120 -> 24

    // Non-looping clamps and auto-pauses at end
    player.setLooping(false);
    player.seekTimeCode(110.0);
    player.play();
    REQUIRE(player.update(1.0) == Approx(120.0));
    REQUIRE(player.isPaused());

    // Seek normalized & stepFrames
    player.seekNormalized(0.5);
    REQUIRE(player.getCurrentTimeCode() == Approx(60.0));
    player.stepFrames(-5);
    REQUIRE(player.getCurrentTimeCode() == Approx(55.0));

    // Stop resets to startTimeCode and pauses
    player.play();
    player.stop();
    REQUIRE(player.isPaused());
    REQUIRE(player.getCurrentTimeCode() == Approx(0.0));
}

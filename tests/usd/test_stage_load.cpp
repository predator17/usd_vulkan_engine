#include <catch2/catch_all.hpp>

#include "scene/scene.hpp"
#include "usd/stage.hpp"
#include "usd/stage_internal.hpp"

#include <glm/gtc/epsilon.hpp>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using Catch::Approx;
using usd_vk::USDStage;
using usd_vk::USDStageInternal;

namespace {

std::string dataPath(const std::string& relative) {
    return std::string(TEST_DATA_DIR) + "/" + relative;
}

struct TempFile {
    std::string path;
    TempFile(const std::string& filename, const std::string& content)
        : path((std::filesystem::temp_directory_path() / filename).string()) {
        std::ofstream ofs(path);
        ofs << content;
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("USDStage: Default construction", "[usd][stage]") {
    USDStage stage;

    REQUIRE_FALSE(stage.isValid());
    REQUIRE(USDStageInternal::getRawStage(stage) == nullptr);
    REQUIRE(stage.getFilePath().empty());
    REQUIRE(stage.getPath().empty());
    REQUIRE(stage.getRootPrimPath().empty());
    REQUIRE(stage.getStartTimeCode() == Approx(0.0));
    REQUIRE(stage.getEndTimeCode() == Approx(0.0));
    REQUIRE(stage.getTimeCodesPerSecond() == Approx(24.0));
    REQUIRE(stage.getUpAxis() == "Y");
}

TEST_CASE("USDStage: Failure on nonexistent and invalid files", "[usd][stage]") {
    USDStage stage;

    SECTION("Nonexistent file returns false and leaves stage invalid") {
        REQUIRE_FALSE(stage.load("/path/that/does/not/exist.usda"));
        REQUIRE_FALSE(stage.isValid());
        REQUIRE(USDStageInternal::getRawStage(stage) == nullptr);
    }

    SECTION("Empty path returns false") {
        REQUIRE_FALSE(stage.load(""));
        REQUIRE_FALSE(stage.isValid());
    }

    SECTION("Malformed non-USD file fails cleanly") {
        TempFile bad("usd_vk_test_invalid.usda", "This is definitely not a valid USD file\n");
        REQUIRE_FALSE(stage.load(bad.path));
        REQUIRE_FALSE(stage.isValid());
        REQUIRE(USDStageInternal::getRawStage(stage) == nullptr);
    }

    SECTION("Failed load clears previously valid stage") {
        TempFile good("usd_vk_test_good_then_bad.usda",
                      "#usda 1.0\n(\n    defaultPrim = \"World\"\n)\ndef Xform \"World\" {}\n");
        REQUIRE(stage.load(good.path));
        REQUIRE(stage.isValid());

        REQUIRE_FALSE(stage.load("/nonexistent/should_fail.usda"));
        REQUIRE_FALSE(stage.isValid());
        REQUIRE(USDStageInternal::getRawStage(stage) == nullptr);
    }
}

TEST_CASE("USDStage: Basic stage lifecycle, metadata, and unload", "[usd][stage]") {
    TempFile stageFile("usd_vk_test_metadata.usda", "#usda 1.0\n"
                                                    "(\n"
                                                    "    defaultPrim = \"MyRoot\"\n"
                                                    "    startTimeCode = 100\n"
                                                    "    endTimeCode = 200\n"
                                                    "    timeCodesPerSecond = 30\n"
                                                    "    metersPerUnit = 0.01\n"
                                                    "    upAxis = \"Z\"\n"
                                                    ")\n"
                                                    "def Xform \"MyRoot\" {\n"
                                                    "    def Xform \"Child\" {}\n"
                                                    "}\n");

    USDStage stage;
    REQUIRE(stage.load(stageFile.path));
    REQUIRE(stage.isValid());
    REQUIRE(USDStageInternal::getRawStage(stage) != nullptr);
    REQUIRE(stage.getFilePath() == stageFile.path);
    REQUIRE(stage.getRootPrimPath() == "/MyRoot");
    REQUIRE(stage.getStartTimeCode() == Approx(100.0));
    REQUIRE(stage.getEndTimeCode() == Approx(200.0));
    REQUIRE(stage.getTimeCodesPerSecond() == Approx(30.0));
    REQUIRE(stage.hasAuthoredMetersPerUnit());
    REQUIRE(stage.getMetersPerUnit() == Approx(0.01));
    REQUIRE(stage.getUpAxis() == "Z");

    // Verify canonical Z-up + cm -> Y-up + m stage root transform
    const glm::mat4 rootXf = stage.getStageRootTransform();
    const glm::vec3 converted = glm::vec3(rootXf * glm::vec4(100.0f, 200.0f, 300.0f, 1.0f));
    REQUIRE(converted.x == Approx(1.0f).margin(1e-5f));
    REQUIRE(converted.y == Approx(3.0f).margin(1e-5f));
    REQUIRE(converted.z == Approx(-2.0f).margin(1e-5f));

    // Unload clears all state
    stage.unload();
    REQUIRE_FALSE(stage.isValid());
    REQUIRE(USDStageInternal::getRawStage(stage) == nullptr);
    REQUIRE(stage.getRootPrimPath().empty());
}

TEST_CASE("USDStage: Reloading different files and fallback root prim", "[usd][stage]") {
    TempFile file1("usd_vk_test_file1.usda", "#usda 1.0\ndef Xform \"Root1\" {}\n");
    TempFile file2("usd_vk_test_file2.usda", "#usda 1.0\ndef Xform \"Root2\" {}\n");

    USDStage stage;
    REQUIRE(stage.load(file1.path));
    REQUIRE(stage.getRootPrimPath() == "/Root1");

    REQUIRE(stage.load(file2.path));
    REQUIRE(stage.getRootPrimPath() == "/Root2");

    // Reload same file cleanly
    REQUIRE(stage.load(file2.path));
    REQUIRE(stage.isValid());
}

TEST_CASE("USDStage: Valid USDA variants and external references", "[usd][stage]") {
    TempFile varFile("usd_vk_test_variants.usda", "#usda 1.0\n"
                                                  "(\n"
                                                  "    defaultPrim = \"Root\"\n"
                                                  "    metersPerUnit = 1.0\n"
                                                  "    upAxis = \"Y\"\n"
                                                  ")\n"
                                                  "def Xform \"Root\" (\n"
                                                  "    variants = {\n"
                                                  "        string shading = \"default\"\n"
                                                  "    }\n"
                                                  "    prepend variantSets = \"shading\"\n"
                                                  ")\n"
                                                  "{\n"
                                                  "    variantSet \"shading\" = {\n"
                                                  "        \"default\" {\n"
                                                  "            def Xform \"DefaultChild\" {}\n"
                                                  "        }\n"
                                                  "        \"metal\" {\n"
                                                  "            def Xform \"MetalChild\" {}\n"
                                                  "        }\n"
                                                  "    }\n"
                                                  "}\n");

    USDStage stage;
    REQUIRE(stage.load(varFile.path));
    REQUIRE(stage.getVariantSelection("/Root", "shading") == "default");
    REQUIRE(USDStageInternal::getRawStage(stage)->GetPrimAtPath(pxr::SdfPath("/Root/DefaultChild")).IsValid());
    REQUIRE_FALSE(USDStageInternal::getRawStage(stage)->GetPrimAtPath(pxr::SdfPath("/Root/MetalChild")).IsValid());

    REQUIRE(stage.setVariantSelection("/Root", "shading", "metal"));
    REQUIRE(stage.getVariantSelection("/Root", "shading") == "metal");
    REQUIRE(USDStageInternal::getRawStage(stage)->GetPrimAtPath(pxr::SdfPath("/Root/MetalChild")).IsValid());
    REQUIRE_FALSE(stage.setVariantSelection("/Root", "shading", "nonexistent_variant"));

    // Valid USDA reference syntax
    TempFile refFile("usd_vk_test_ref_target.usda", "#usda 1.0\n(\n    defaultPrim = \"Referenced\"\n)\n"
                                                    "def Xform \"Referenced\" {\n    def Xform \"Nested\" {}\n}\n");
    TempFile mainFile("usd_vk_test_ref_main.usda",
                      "#usda 1.0\n(\n    defaultPrim = \"Root\"\n)\n"
                      "def Xform \"Root\" (\n"
                      "    prepend references = @./usd_vk_test_ref_target.usda@</Referenced>\n"
                      ") {}\n");

    REQUIRE(stage.load(mainFile.path));
    REQUIRE(stage.isValid());
    REQUIRE(USDStageInternal::getRawStage(stage)->GetPrimAtPath(pxr::SdfPath("/Root/Nested")).IsValid());
}

TEST_CASE("USDStage: Load all production & Tier-1 scenes with real metadata", "[usd][stage][tier1]") {
    USDStage stage;

    SECTION("spinning_cube.usda") {
        REQUIRE(stage.load(dataPath("scenes/spinning_cube.usda")));
        REQUIRE(stage.getRootPrimPath() == "/Root");
        REQUIRE(stage.getStartTimeCode() == Approx(0.0));
        REQUIRE(stage.getEndTimeCode() == Approx(100.0));
        REQUIRE(stage.getTimeCodesPerSecond() == Approx(24.0));
        REQUIRE(stage.getMetersPerUnit() == Approx(1.0));
        REQUIRE(stage.getUpAxis() == "Y");
    }

    SECTION("walk_cycle.usda") {
        REQUIRE(stage.load(dataPath("scenes/walk_cycle.usda")));
        REQUIRE(stage.getRootPrimPath() == "/WalkCharacter");
        REQUIRE(stage.getStartTimeCode() == Approx(0.0));
        REQUIRE(stage.getEndTimeCode() == Approx(24.0));
        REQUIRE(stage.getTimeCodesPerSecond() == Approx(24.0));
    }

    SECTION("01_cornell_box_gi.usda") {
        REQUIRE(stage.load(dataPath("scenes/01_cornell_box_gi.usda")));
        REQUIRE(stage.getRootPrimPath() == "/World");
        REQUIRE(stage.getMetersPerUnit() == Approx(1.0));
        REQUIRE(stage.getUpAxis() == "Y");
    }

    SECTION("02_openpbr_calibration_matrix.usda") {
        REQUIRE(stage.load(dataPath("scenes/02_openpbr_calibration_matrix.usda")));
        REQUIRE(stage.getRootPrimPath() == "/World");
        REQUIRE(stage.getMetersPerUnit() == Approx(1.0));
    }

    SECTION("03_materialx_nodegraph_showcase.usda") {
        REQUIRE(stage.load(dataPath("scenes/03_materialx_nodegraph_showcase.usda")));
        REQUIRE(stage.getRootPrimPath() == "/World");
        REQUIRE(stage.getVariantSelection("/World", "mtlxBindingMode") == "external_mtlx");
        REQUIRE(stage.setVariantSelection("/World", "mtlxBindingMode", "inline_usdshade"));
        REQUIRE(stage.getVariantSelection("/World", "mtlxBindingMode") == "inline_usdshade");
    }

    SECTION("04_usd_composition_instancing.usda payload load & unload") {
        // Open with LoadNone -> PayloadedHero children should NOT be composed yet
        REQUIRE(stage.load(dataPath("scenes/04_usd_composition_instancing.usda"), false));
        REQUIRE_FALSE(stage.arePayloadsLoaded());
        REQUIRE(stage.getStartTimeCode() == Approx(0.0));
        REQUIRE(stage.getEndTimeCode() == Approx(120.0));
        REQUIRE(stage.getTimeCodesPerSecond() == Approx(24.0));

        REQUIRE_FALSE(USDStageInternal::getRawStage(stage)
                          ->GetPrimAtPath(pxr::SdfPath("/World/PayloadedHero/Ornament"))
                          .IsValid());
        // ReferencedHero uses a reference (not payload), so it IS always present
        REQUIRE(USDStageInternal::getRawStage(stage)
                    ->GetPrimAtPath(pxr::SdfPath("/World/ReferencedHero/Ornament"))
                    .IsValid());

        // Load payloads -> PayloadedHero children appear
        REQUIRE(stage.loadPayloads());
        REQUIRE(stage.arePayloadsLoaded());
        REQUIRE(USDStageInternal::getRawStage(stage)
                    ->GetPrimAtPath(pxr::SdfPath("/World/PayloadedHero/Ornament"))
                    .IsValid());

        // Unload payloads -> PayloadedHero children disappear again
        REQUIRE(stage.unloadPayloads());
        REQUIRE_FALSE(stage.arePayloadsLoaded());
        REQUIRE_FALSE(USDStageInternal::getRawStage(stage)
                          ->GetPrimAtPath(pxr::SdfPath("/World/PayloadedHero/Ornament"))
                          .IsValid());
    }

    SECTION("05_lumen_gi_alcove_corridor.usda") {
        REQUIRE(stage.load(dataPath("scenes/05_lumen_gi_alcove_corridor.usda")));
        REQUIRE(stage.getRootPrimPath() == "/World");
        REQUIRE(stage.getStartTimeCode() == Approx(0.0));
        REQUIRE(stage.getEndTimeCode() == Approx(120.0));
        REQUIRE(stage.getTimeCodesPerSecond() == Approx(24.0));
    }
}

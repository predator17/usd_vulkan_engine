#include <catch2/catch_all.hpp>

#include "command/command.hpp"
#include "command/command_history.hpp"
#include "command/command_registry.hpp"
#include "command/command_types.hpp"
#include "scene/scene.hpp"
#include "scene/selection.hpp"

#include <glm/glm.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using Catch::Approx;
using namespace usd_vk;

namespace {

std::string dataPath(const std::string& relative) {
    return std::string(TEST_DATA_DIR) + "/" + relative;
}

struct TempUsdFile {
    std::string path;

    TempUsdFile(const std::string& filename, const std::string& content)
        : path((std::filesystem::temp_directory_path() / filename).string()) {
        std::ofstream ofs(path);
        ofs << content;
    }

    ~TempUsdFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

class SetValueCommand final : public ICommand {
public:
    SetValueCommand(int& target, int newVal, std::string displayLabel, std::vector<std::string>* log = nullptr,
                    bool coalescable = false, bool failExecute = false, bool undoable = true,
                    RiskTier tier = RiskTier::SessionMutate)
        : m_target(target), m_before(target), m_after(newVal), m_label(std::move(displayLabel)), m_log(log),
          m_coalescable(coalescable), m_failExecute(failExecute), m_undoable(undoable), m_tier(tier) {}

    [[nodiscard]] std::string_view id() const noexcept override { return "test.set_value"; }
    [[nodiscard]] std::string label() const override { return m_label; }
    [[nodiscard]] RiskTier riskTier() const noexcept override { return m_tier; }
    [[nodiscard]] bool isUndoable() const noexcept override { return m_undoable; }

    [[nodiscard]] CommandResult execute() override {
        if (m_log != nullptr) {
            m_log->push_back("exec:" + m_label);
        }
        if (m_failExecute) {
            return CommandResult::failure("Simulated failure in " + m_label);
        }
        m_before = m_target;
        if (m_before == m_after) {
            return CommandResult::noOp("Value unchanged");
        }
        m_target = m_after;
        return CommandResult::success("Set value", true, CommandValue(m_after));
    }

    [[nodiscard]] CommandResult undo() override {
        if (!m_undoable) {
            return CommandResult::failure("Not undoable");
        }
        if (m_log != nullptr) {
            m_log->push_back("undo:" + m_label);
        }
        m_target = m_before;
        return CommandResult::success("Undid value", true, CommandValue(m_before));
    }

    [[nodiscard]] CommandResult redo() override {
        if (m_log != nullptr) {
            m_log->push_back("redo:" + m_label);
        }
        m_target = m_after;
        return CommandResult::success("Redid value", true, CommandValue(m_after));
    }

    [[nodiscard]] bool canMergeWith(const ICommand& next) const noexcept override {
        if (!m_coalescable || next.id() != id()) {
            return false;
        }
        const auto* other = dynamic_cast<const SetValueCommand*>(&next);
        return other != nullptr && other->m_coalescable && (&other->m_target == &m_target);
    }

    void mergeWith(ICommand& next) override {
        auto* other = dynamic_cast<SetValueCommand*>(&next);
        if (other != nullptr) {
            m_after = other->m_after;
            m_label = other->m_label;
        }
    }

private:
    int& m_target;
    int m_before = 0;
    int m_after = 0;
    std::string m_label;
    std::vector<std::string>* m_log = nullptr;
    bool m_coalescable = false;
    bool m_failExecute = false;
    bool m_undoable = true;
    RiskTier m_tier = RiskTier::SessionMutate;
};

} // namespace

//==============================================================================
// 1. SelectionSet Invariants, O(1) Summaries & Ancestor Precomputation
//==============================================================================

TEST_CASE("SelectionSet: Empty defaults, item normalization, and monotonic revisions", "[command][selection]") {
    SelectionSet sel;

    REQUIRE(sel.empty());
    REQUIRE(sel.size() == 0);
    REQUIRE(sel.primary() == nullptr);
    REQUIRE(sel.primaryPrimPath().empty());
    REQUIRE(sel.revision() == 0);
    REQUIRE_FALSE(sel.isPrimSelected("/World"));
    REQUIRE_FALSE(sel.isAncestorOfPrimary("/World"));
    REQUIRE_FALSE(sel.getPrimSummary("/World").isAnySelected());
    REQUIRE_FALSE(sel.clear());
    REQUIRE(sel.revision() == 0);

    // Invalid item validation
    REQUIRE_FALSE(SelectionItem{}.isValid());
    REQUIRE_FALSE(SelectionItem{"", 3}.isValid());
    REQUIRE(SelectionItem{"/World/Box", -1}.isValid());
    REQUIRE_FALSE(SelectionItem{"/World/Box", -1}.isPointInstance());
    REQUIRE(SelectionItem{"/World/Instancer", 0}.isPointInstance());

    // setSingle + negative pointInstanceIndex normalization + idempotency
    REQUIRE(sel.setSingle("/World/Geometry/TallBox", -5));
    REQUIRE(sel.revision() == 1);
    REQUIRE(sel.size() == 1);
    REQUIRE(sel.primary() != nullptr);
    REQUIRE(sel.primary()->primPath == "/World/Geometry/TallBox");
    REQUIRE(sel.primary()->pointInstanceIndex == -1);
    REQUIRE(sel.primaryPrimPath() == "/World/Geometry/TallBox");
    REQUIRE(sel.contains("/World/Geometry/TallBox"));
    REQUIRE(sel.contains(SelectionItem{"/World/Geometry/TallBox", -1}));
    REQUIRE(sel.isItemPrimary(SelectionItem{"/World/Geometry/TallBox", -1}));

    // Setting the exact same selection is a no-op and does NOT bump revision
    REQUIRE_FALSE(sel.setSingle("/World/Geometry/TallBox"));
    REQUIRE(sel.revision() == 1);

    // Setting an invalid item clears the selection
    REQUIRE(sel.setSingle(SelectionItem{}));
    REQUIRE(sel.empty());
    REQUIRE(sel.revision() == 2);
}

TEST_CASE("SelectionSet: Set algebra (Replace, Add, Toggle, Remove) & operator==", "[command][selection]") {
    SelectionSet sel;
    const SelectionItem a{"/World/A", -1};
    const SelectionItem b{"/World/B", -1};
    const SelectionItem c{"/World/C", -1};
    const SelectionItem invalid{"", -1};

    // setItems deduplicates and filters invalid entries while preserving order
    const std::vector<SelectionItem> initial = {a, invalid, b, a};
    REQUIRE(sel.setItems(initial));
    REQUIRE(sel.size() == 2);
    REQUIRE(sel.items() == std::vector<SelectionItem>{a, b});
    REQUIRE(*sel.primary() == b);
    const uint64_t rev1 = sel.revision();

    // add existing item is a no-op
    REQUIRE_FALSE(sel.add(a));
    REQUIRE(sel.revision() == rev1);

    // add new item appends and makes it primary
    REQUIRE(sel.add(c));
    REQUIRE(sel.items() == std::vector<SelectionItem>{a, b, c});
    REQUIRE(*sel.primary() == c);

    // toggle existing primary removes it and promotes previous back item
    REQUIRE(sel.toggle(c));
    REQUIRE(sel.items() == std::vector<SelectionItem>{a, b});
    REQUIRE(*sel.primary() == b);

    // toggleItems deduplicates its input so duplicates do NOT double-toggle
    const std::vector<SelectionItem> toggleBatch = {b, c, b, invalid};
    REQUIRE(sel.apply(SelectionOp::Toggle, toggleBatch));
    REQUIRE(sel.items() == std::vector<SelectionItem>{a, c});
    REQUIRE(*sel.primary() == c);

    // removeItems removes specified items cleanly
    const std::vector<SelectionItem> removeBatch = {a};
    REQUIRE(sel.apply(SelectionOp::Remove, removeBatch));
    REQUIRE(sel.items() == std::vector<SelectionItem>{c});
    REQUIRE(*sel.primary() == c);

    // operator== compares semantic items only, ignoring revision
    SelectionSet other;
    REQUIRE(other.setSingle(c));
    REQUIRE(sel.revision() != other.revision());
    REQUIRE(sel == other);

    // SelectionOp string helpers
    REQUIRE(selectionOpToString(SelectionOp::Replace) == "replace");
    REQUIRE(selectionOpToString(SelectionOp::Add) == "add");
    REQUIRE(selectionOpToString(SelectionOp::Toggle) == "toggle");
    REQUIRE(selectionOpToString(SelectionOp::Remove) == "remove");
    REQUIRE(selectionOpFromString("replace") == SelectionOp::Replace);
    REQUIRE(selectionOpFromString("add") == SelectionOp::Add);
    REQUIRE(selectionOpFromString("toggle") == SelectionOp::Toggle);
    REQUIRE(selectionOpFromString("remove") == SelectionOp::Remove);
    REQUIRE_FALSE(selectionOpFromString("bogus").has_value());
}

TEST_CASE("SelectionSet: O(1) PrimSelectionSummary, PointInstancer badges & primary ancestors",
          "[command][selection]") {
    SelectionSet sel;

    const SelectionItem p7{"/World/Field", 7};
    const SelectionItem p42{"/World/Field", 42};
    const SelectionItem box{"/World/Geometry/TallBox", -1};

    REQUIRE(sel.add(p7));
    REQUIRE(sel.add(p42));

    // O(1) PrimSelectionSummary with primary on PointInstancer
    PrimSelectionSummary fieldSum = sel.getPrimSummary("/World/Field");
    REQUIRE(fieldSum.isAnySelected());
    REQUIRE_FALSE(fieldSum.wholePrimSelected);
    REQUIRE(fieldSum.pointInstanceCount == 2);
    REQUIRE(fieldSum.firstPointInstanceIndex == 7);
    REQUIRE(fieldSum.primaryPointInstanceIndex == 42);
    REQUIRE(fieldSum.containsPrimary);
    REQUIRE(sel.contains(p7));
    REQUIRE(sel.contains(p42));
    REQUIRE_FALSE(sel.contains("/World/Field", -1));
    REQUIRE_FALSE(sel.contains("/World/Field", 99));

    // Ancestor check for /World/Field
    REQUIRE(sel.isAncestorOfPrimary("/"));
    REQUIRE(sel.isAncestorOfPrimary("/World"));
    REQUIRE_FALSE(sel.isAncestorOfPrimary("/World/Field"));
    REQUIRE_FALSE(sel.isAncestorOfPrimary("/Wor"));

    // Adding TallBox moves primary away from /World/Field
    REQUIRE(sel.add(box));
    fieldSum = sel.getPrimSummary("/World/Field");
    REQUIRE_FALSE(fieldSum.containsPrimary);
    REQUIRE(fieldSum.primaryPointInstanceIndex == -1);
    REQUIRE(fieldSum.firstPointInstanceIndex == 7);
    REQUIRE(fieldSum.pointInstanceCount == 2);

    const PrimSelectionSummary boxSum = sel.getPrimSummary("/World/Geometry/TallBox");
    REQUIRE(boxSum.wholePrimSelected);
    REQUIRE(boxSum.pointInstanceCount == 0);
    REQUIRE(boxSum.containsPrimary);
    REQUIRE(boxSum.primaryPointInstanceIndex == -1);

    REQUIRE(sel.isAncestorOfPrimary("/"));
    REQUIRE(sel.isAncestorOfPrimary("/World"));
    REQUIRE(sel.isAncestorOfPrimary("/World/Geometry"));
    REQUIRE_FALSE(sel.isAncestorOfPrimary("/World/Geometry/TallBox"));
    REQUIRE_FALSE(sel.isAncestorOfPrimary("/World/Geo"));

    // Path descendant helper avoids sibling prefix collisions
    REQUIRE(isSameOrDescendantPath("/World/Box", "/World/Box"));
    REQUIRE(isSameOrDescendantPath("/World/Box/Child", "/World/Box"));
    REQUIRE(isSameOrDescendantPath("/World/Box", "/"));
    REQUIRE_FALSE(isSameOrDescendantPath("/World/Box2", "/World/Box"));
    REQUIRE_FALSE(isSameOrDescendantPath("/World", "/World/Box"));
}

//==============================================================================
// 2. Scene PointInstancer Canonicalization & Live Selection Bounds
//==============================================================================

TEST_CASE("Scene: PointInstancer canonicalization and computeSelectionBounds on Scene 04",
          "[command][scene][selection]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/04_usd_composition_instancing.usda")));
    REQUIRE(scene.getInstanceCount() > 100);

    // Find PointInstancer instances under /World/InstancedField and a regular mesh
    std::vector<uint32_t> piIndices;
    uint32_t groundIdx = UINT32_MAX;
    for (uint32_t i = 0; i < static_cast<uint32_t>(scene.getInstanceCount()); ++i) {
        const SceneInstance& inst = scene.getInstances()[i];
        if (inst.isPointInstance) {
            piIndices.push_back(i);
            REQUIRE(Scene::canonicalPrimPath(inst) == "/World/InstancedField");
            const SelectionItem item = scene.selectionItemForInstance(i);
            REQUIRE(item.primPath == "/World/InstancedField");
            REQUIRE(item.pointInstanceIndex == inst.instanceIndex);
            REQUIRE(item.isPointInstance());
        } else if (inst.primPath == "/World/GroundPlane") {
            groundIdx = i;
            REQUIRE(Scene::canonicalPrimPath(inst) == "/World/GroundPlane");
            const SelectionItem item = scene.selectionItemForInstance(i);
            REQUIRE(item.primPath == "/World/GroundPlane");
            REQUIRE(item.pointInstanceIndex == -1);
            REQUIRE_FALSE(item.isPointInstance());
        }
    }
    REQUIRE(piIndices.size() == 98); // 100 positions minus invisibleIds = [0, 99]
    REQUIRE(groundIdx != UINT32_MAX);
    REQUIRE_FALSE(scene.selectionItemForInstance(static_cast<uint32_t>(scene.getInstanceCount()) + 5u).isValid());

    // Empty selection -> invalid bounds
    SelectionSet emptySel;
    REQUIRE_FALSE(scene.computeSelectionBounds(emptySel).isValid());

    // Single PointInstancer element -> matches ONLY that individual instance's bounds
    const uint32_t idxA = piIndices.front();
    const uint32_t idxB = piIndices.back();
    const SceneInstance& instA = scene.getInstances()[idxA];
    const SceneInstance& instB = scene.getInstances()[idxB];

    SelectionSet singlePiSel;
    singlePiSel.setSingle(scene.selectionItemForInstance(idxA));
    const Bounds singlePiBounds = scene.computeSelectionBounds(singlePiSel);
    REQUIRE(singlePiBounds.isValid());
    REQUIRE(singlePiBounds.getMin().x == Approx(instA.worldBounds.getMin().x).margin(1e-4f));
    REQUIRE(singlePiBounds.getMin().y == Approx(instA.worldBounds.getMin().y).margin(1e-4f));
    REQUIRE(singlePiBounds.getMin().z == Approx(instA.worldBounds.getMin().z).margin(1e-4f));
    REQUIRE(singlePiBounds.getMax().x == Approx(instA.worldBounds.getMax().x).margin(1e-4f));
    REQUIRE(singlePiBounds.getMax().y == Approx(instA.worldBounds.getMax().y).margin(1e-4f));
    REQUIRE(singlePiBounds.getMax().z == Approx(instA.worldBounds.getMax().z).margin(1e-4f));

    // Union of 2 distinct point instances
    SelectionSet pairPiSel;
    pairPiSel.add(scene.selectionItemForInstance(idxA));
    pairPiSel.add(scene.selectionItemForInstance(idxB));
    const Bounds pairBounds = scene.computeSelectionBounds(pairPiSel);
    Bounds expectedPair;
    expectedPair.expand(instA.worldBounds);
    expectedPair.expand(instB.worldBounds);
    REQUIRE(pairBounds.isValid());
    REQUIRE(glm::length(pairBounds.getMin() - expectedPair.getMin()) == Approx(0.0f).margin(1e-4f));
    REQUIRE(glm::length(pairBounds.getMax() - expectedPair.getMax()) == Approx(0.0f).margin(1e-4f));

    // Whole PointInstancer prim -> strictly larger than a single instance and covers all 100
    SelectionSet wholePiSel;
    wholePiSel.setSingle("/World/InstancedField");
    const Bounds wholePiBounds = scene.computeSelectionBounds(wholePiSel);
    REQUIRE(wholePiBounds.isValid());
    REQUIRE(wholePiBounds.getRadius() > singlePiBounds.getRadius() * 5.0f);

    // Descendant Xform bounds track live animation transforms
    SelectionSet orbitSel;
    orbitSel.setSingle("/World/OrbitRig");
    const Bounds orbitT0 = scene.computeSelectionBounds(orbitSel);
    REQUIRE(orbitT0.isValid());
    REQUIRE(scene.updateAnimationAtTimeCode(60.0));
    const Bounds orbitT60 = scene.computeSelectionBounds(orbitSel);
    REQUIRE(orbitT60.isValid());
    // At t=0: x = -2 + 1.5 = -0.5; at t=60 (rotateY=180): x = +2 - 1.5 = +0.5 -> exact 1.0m shift
    REQUIRE(glm::length(orbitT60.getCenter() - orbitT0.getCenter()) == Approx(1.0f).margin(1e-2f));

    // CPU raycast directly into a PointInstancer element hits that exact canonical SelectionItem
    const glm::vec3 targetCenter = instA.worldBounds.getCenter();
    const glm::vec3 rayOrigin = targetCenter + glm::vec3(0.0f, 3.0f, 0.0f);
    const glm::vec3 rayDir(0.0f, -1.0f, 0.0f);
    const auto piHit = scene.raycastPickCPU(rayOrigin, rayDir);
    REQUIRE(piHit.has_value());
    REQUIRE(piHit->item == SelectionItem{"/World/InstancedField", instA.instanceIndex});
    REQUIRE(piHit->distance > 0.0f);
    REQUIRE(glm::length(piHit->worldPos - (rayOrigin + piHit->distance * rayDir)) == Approx(0.0f).margin(1e-3f));
}

TEST_CASE("Scene: computeSelectionBounds volume/hierarchy fallback & SelectionSet 38K O(1) lookup",
          "[command][scene][selection]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/06_curves_points_volumes.usda")));
    REQUIRE(scene.getVolumeCount() >= 1);

    const SceneVolume* cloudVol = scene.findVolumeByPath("/World/Volumes/CloudPlume");
    REQUIRE(cloudVol != nullptr);
    REQUIRE(cloudVol->worldBounds.isValid());

    SelectionSet volSel;
    volSel.setSingle("/World/Volumes/CloudPlume");
    const Bounds volBounds = scene.computeSelectionBounds(volSel);
    REQUIRE(volBounds.isValid());
    REQUIRE(glm::length(volBounds.getMin() - cloudVol->worldBounds.getMin()) == Approx(0.0f).margin(1e-4f));
    REQUIRE(glm::length(volBounds.getMax() - cloudVol->worldBounds.getMax()) == Approx(0.0f).margin(1e-4f));

    // Parent scope containing only volume resolves via descendant volume bounds
    SelectionSet scopeSel;
    scopeSel.setSingle("/World/Volumes");
    const Bounds scopeBounds = scene.computeSelectionBounds(scopeSel);
    REQUIRE(scopeBounds.isValid());
    REQUIRE(glm::length(scopeBounds.getCenter() - cloudVol->worldBounds.getCenter()) == Approx(0.0f).margin(1e-4f));

    // Verify O(1) Outliner lookup across 38,000 synthetic prim paths
    SelectionSet largeSel;
    std::vector<SelectionItem> batch;
    batch.reserve(256);
    for (int i = 0; i < 256; ++i) {
        batch.push_back(SelectionItem{"/World/City/Block_" + std::to_string(i) + "/Mesh", -1});
    }
    REQUIRE(largeSel.setItems(batch));
    size_t selectedHits = 0;
    size_t ancestorHits = 0;
    for (int i = 0; i < 38000; ++i) {
        const std::string path = "/World/City/Block_" + std::to_string(i) + "/Mesh";
        if (largeSel.getPrimSummary(path).wholePrimSelected) {
            ++selectedHits;
        }
        if (largeSel.isAncestorOfPrimary(path)) {
            ++ancestorHits;
        }
    }
    REQUIRE(selectedHits == 256);
    REQUIRE(ancestorHits == 0);
    REQUIRE(largeSel.isAncestorOfPrimary("/World/City/Block_255"));
    REQUIRE(largeSel.isAncestorOfPrimary("/World/City"));
    REQUIRE(largeSel.isAncestorOfPrimary("/World"));
}

//==============================================================================
// 3. CPU Raycast Picking (Front-Most, Glass Skip, Depth-Cycling, Hidden Prims)
//==============================================================================

TEST_CASE("Scene: raycastPickCPU front-most, transparent glass skip, depth-cycling, and hidden prims",
          "[command][scene][raycast]") {
    const std::string usda = R"USDA(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "GlassMat" {
            token outputs:surface.connect = </World/Looks/GlassMat/Shader.outputs:surface>
            def Shader "Shader" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.9, 0.95, 1.0)
                float inputs:opacity = 0.25
                float inputs:roughness = 0.05
                float inputs:ior = 1.5
                token outputs:surface
            }
        }
        def Material "OpaqueMat" {
            token outputs:surface.connect = </World/Looks/OpaqueMat/Shader.outputs:surface>
            def Shader "Shader" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.8, 0.2, 0.2)
                float inputs:opacity = 1.0
                float inputs:roughness = 0.5
                token outputs:surface
            }
        }
    }

    def Mesh "FrontGlass" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/GlassMat>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, 2), (1, -1, 2), (1, 1, 2), (-1, 1, 2)]
        uniform token subdivisionScheme = "none"
    }

    def Mesh "MidOpaque" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/OpaqueMat>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)]
        float3 xformOp:scale = (2, 0.5, 1)
        uniform token[] xformOpOrder = ["xformOp:scale"]
        uniform token subdivisionScheme = "none"
    }

    def Mesh "BackOpaque" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/OpaqueMat>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, -2), (1, -1, -2), (1, 1, -2), (-1, 1, -2)]
        uniform token subdivisionScheme = "none"
    }
}
)USDA";

    TempUsdFile file("usd_vk_test_raycast_layers.usda", usda);
    Scene scene;
    REQUIRE(scene.load(file.path));
    REQUIRE(scene.getInstanceCount() == 3);

    const glm::vec3 origin(0.0f, 0.0f, 5.0f);
    const glm::vec3 dir(0.0f, 0.0f, -2.5f); // Unnormalized on purpose to test normalization

    // 1) Default pick hits front-most glass plane at distance 3.0
    const auto hit0 = scene.raycastPickCPU(origin, dir);
    REQUIRE(hit0.has_value());
    REQUIRE(hit0->item.primPath == "/World/FrontGlass");
    REQUIRE(hit0->distance == Approx(3.0f).margin(1e-4f));
    REQUIRE(hit0->worldPos.z == Approx(2.0f).margin(1e-4f));

    // 2) skipTransparentGlass bypasses FrontGlass and hits non-uniformly scaled MidOpaque at distance 5.0
    RaycastPickFilter glassFilter;
    glassFilter.skipTransparentGlass = true;
    const auto hitGlassSkip = scene.raycastPickCPU(origin, dir, glassFilter);
    REQUIRE(hitGlassSkip.has_value());
    REQUIRE(hitGlassSkip->item.primPath == "/World/MidOpaque");
    REQUIRE(hitGlassSkip->distance == Approx(5.0f).margin(1e-4f));
    REQUIRE(hitGlassSkip->worldPos.z == Approx(0.0f).margin(1e-4f));

    // 3) Depth-layer cycling via excludeSceneInstances
    RaycastPickFilter cycleFilter;
    cycleFilter.excludeSceneInstances.push_back(hit0->sceneInstanceIndex);
    const auto hit1 = scene.raycastPickCPU(origin, dir, cycleFilter);
    REQUIRE(hit1.has_value());
    REQUIRE(hit1->item.primPath == "/World/MidOpaque");
    REQUIRE(hit1->distance == Approx(5.0f).margin(1e-4f));

    cycleFilter.excludeSceneInstances.push_back(hit1->sceneInstanceIndex);
    const auto hit2 = scene.raycastPickCPU(origin, dir, cycleFilter);
    REQUIRE(hit2.has_value());
    REQUIRE(hit2->item.primPath == "/World/BackOpaque");
    REQUIRE(hit2->distance == Approx(7.0f).margin(1e-4f));

    cycleFilter.excludeSceneInstances.push_back(hit2->sceneInstanceIndex);
    const auto hitNone = scene.raycastPickCPU(origin, dir, cycleFilter);
    REQUIRE_FALSE(hitNone.has_value());

    // 4) Hidden prims are skipped cleanly and restored when made visible again
    REQUIRE(scene.setPrimVisible("/World/FrontGlass", false));
    const auto hitAfterHide = scene.raycastPickCPU(origin, dir);
    REQUIRE(hitAfterHide.has_value());
    REQUIRE(hitAfterHide->item.primPath == "/World/MidOpaque");

    REQUIRE(scene.setPrimVisible("/World/FrontGlass", true));
    const auto hitAfterShow = scene.raycastPickCPU(origin, dir);
    REQUIRE(hitAfterShow.has_value());
    REQUIRE(hitAfterShow->item.primPath == "/World/FrontGlass");

    // 5) Degenerate rays safely return std::nullopt
    REQUIRE_FALSE(scene.raycastPickCPU(origin, glm::vec3(0.0f)).has_value());
    REQUIRE_FALSE(scene.raycastPickCPU(origin, glm::vec3(0.0f, 0.0f, 1.0f)).has_value());
    REQUIRE_FALSE(
        scene.raycastPickCPU(glm::vec3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f), dir).has_value());
}

//==============================================================================
// 4. CommandValue, CommandRegistry, CompoundCommand & CommandHistory
//==============================================================================

TEST_CASE("CommandValue: Type fidelity (no const char* -> bool trap) and arg helpers", "[command]") {
    const CommandValue vNull;
    const CommandValue vBool(true);
    const CommandValue vInt32(42);
    const CommandValue vDouble(3.5);
    const CommandValue vCStr("replace");
    const CommandValue vList(std::vector<std::string>{"a", "b"});
    const CommandValue vItems(std::vector<SelectionItem>{SelectionItem{"/World/Box", -1}});

    REQUIRE(vNull.isNull());
    REQUIRE(vBool.isBool());
    REQUIRE(vBool.asBool() == true);
    REQUIRE(vInt32.isInt());
    REQUIRE(vInt32.asInt() == 42);
    REQUIRE(vInt32.asDouble() == Approx(42.0));
    REQUIRE(vDouble.isDouble());
    REQUIRE(vDouble.asDouble() == Approx(3.5));

    // Critical: string literal must map to std::string, NEVER bool!
    REQUIRE(vCStr.isString());
    REQUIRE_FALSE(vCStr.isBool());
    REQUIRE(vCStr.asString() == "replace");

    REQUIRE(vList.isStringList());
    REQUIRE(vList.asStringList()->size() == 2);
    REQUIRE(vItems.isSelectionItems());
    REQUIRE(vItems.asSelectionItems()->size() == 1);

    CommandArgs args{{"op", "add"},
                     {"reveal", true},
                     {"count", 7},
                     {"scale", 1.25},
                     {"items", std::vector<SelectionItem>{SelectionItem{"/World/A", 3}}}};
    REQUIRE(getCommandArgString(args, "op") == "add");
    REQUIRE(getCommandArgString(args, "missing", "fallback") == "fallback");
    REQUIRE(getCommandArgBool(args, "reveal") == true);
    REQUIRE(getCommandArgInt(args, "count") == 7);
    REQUIRE(getCommandArgDouble(args, "scale") == Approx(1.25));
    REQUIRE(getCommandArgDouble(args, "count") == Approx(7.0));
    REQUIRE(getCommandArgSelectionItems(args, "items") != nullptr);
    REQUIRE(getCommandArgSelectionItems(args, "items")->front() == SelectionItem{"/World/A", 3});
}

TEST_CASE("CompoundCommand: Atomic execute, reverse undo, and rollback on mid-flight failure", "[command]") {
    SECTION("Success executes forward, undo reverses, redo reapplies") {
        int a = 0;
        int b = 0;
        std::vector<std::string> log;

        CompoundCommand compound("Batch Edit", "test.batch");
        compound.add(
            std::make_unique<SetValueCommand>(a, 10, "A=10", &log, false, false, true, RiskTier::ViewportOnly));
        compound.add(
            std::make_unique<SetValueCommand>(b, 20, "B=20", &log, false, false, true, RiskTier::SessionMutate));

        REQUIRE(compound.size() == 2);
        REQUIRE(compound.isUndoable());
        REQUIRE(compound.riskTier() == RiskTier::SessionMutate);

        const CommandResult execRes = compound.execute();
        REQUIRE(execRes.ok);
        REQUIRE(execRes.changed);
        REQUIRE(a == 10);
        REQUIRE(b == 20);
        REQUIRE(log == std::vector<std::string>{"exec:A=10", "exec:B=20"});

        log.clear();
        const CommandResult undoRes = compound.undo();
        REQUIRE(undoRes.ok);
        REQUIRE(a == 0);
        REQUIRE(b == 0);
        REQUIRE(log == std::vector<std::string>{"undo:B=20", "undo:A=10"});

        log.clear();
        const CommandResult redoRes = compound.redo();
        REQUIRE(redoRes.ok);
        REQUIRE(a == 10);
        REQUIRE(b == 20);
        REQUIRE(log == std::vector<std::string>{"redo:A=10", "redo:B=20"});
    }

    SECTION("Failure at step 2 atomically rolls back step 1 then step 0") {
        int a = 1;
        int b = 2;
        int c = 3;
        std::vector<std::string> log;

        CompoundCommand compound("Failing Batch");
        compound.add(std::make_unique<SetValueCommand>(a, 100, "A=100", &log));
        compound.add(std::make_unique<SetValueCommand>(b, 200, "B=200", &log));
        compound.add(std::make_unique<SetValueCommand>(c, 300, "C=fail", &log, false, /*failExecute=*/true));

        const CommandResult res = compound.execute();
        REQUIRE_FALSE(res.ok);
        REQUIRE(a == 1);
        REQUIRE(b == 2);
        REQUIRE(c == 3);
        REQUIRE(log == std::vector<std::string>{"exec:A=100", "exec:B=200", "exec:C=fail", "undo:B=200", "undo:A=100"});
    }
}

TEST_CASE("CommandHistory: Undo/redo, no-op & non-undoable preservation, coalescing, and bounded depth",
          "[command][history]") {
    SECTION("Undo, redo, branching clear, and non-undoable preservation") {
        int val = 0;
        CommandHistory history(16);

        REQUIRE_FALSE(history.canUndo());
        REQUIRE_FALSE(history.canRedo());
        REQUIRE(history.undoLabel().empty());
        REQUIRE(history.redoLabel().empty());

        REQUIRE(history.execute(std::make_unique<SetValueCommand>(val, 1, "Set 1")).ok);
        REQUIRE(history.execute(std::make_unique<SetValueCommand>(val, 2, "Set 2")).ok);
        REQUIRE(val == 2);
        REQUIRE(history.undoCount() == 2);
        REQUIRE(history.undoLabel() == "Set 2");

        // No-op command does NOT push onto undo stack
        const CommandResult noOpRes = history.execute(std::make_unique<SetValueCommand>(val, 2, "NoOp 2"));
        REQUIRE(noOpRes.ok);
        REQUIRE_FALSE(noOpRes.changed);
        REQUIRE(history.undoCount() == 2);

        // Undo once -> redo stack has "Set 2"
        REQUIRE(history.undo().ok);
        REQUIRE(val == 1);
        REQUIRE(history.canRedo());
        REQUIRE(history.redoLabel() == "Set 2");

        // Non-undoable viewport command MUST NOT wipe redo stack or push to undo stack
        int viewportCounter = 0;
        REQUIRE(history
                    .execute(std::make_unique<SetValueCommand>(viewportCounter, 99, "Frame Viewport", nullptr, false,
                                                               false, /*undoable=*/false, RiskTier::ViewportOnly))
                    .ok);
        REQUIRE(viewportCounter == 99);
        REQUIRE(history.undoCount() == 1);
        REQUIRE(history.redoCount() == 1);

        // Failed command MUST NOT disturb undo/redo stacks
        REQUIRE_FALSE(
            history.execute(std::make_unique<SetValueCommand>(val, 50, "Fail", nullptr, false, /*failExecute=*/true))
                .ok);
        REQUIRE(val == 1);
        REQUIRE(history.undoCount() == 1);
        REQUIRE(history.redoCount() == 1);

        // Redo restores 2
        REQUIRE(history.redo().ok);
        REQUIRE(val == 2);
        REQUIRE_FALSE(history.canRedo());

        // Undo then branch with new edit clears redo stack
        REQUIRE(history.undo().ok);
        REQUIRE(history.canRedo());
        REQUIRE(history.execute(std::make_unique<SetValueCommand>(val, 3, "Set 3")).ok);
        REQUIRE(val == 3);
        REQUIRE_FALSE(history.canRedo());
        REQUIRE(history.undoCount() == 2);
    }

    SECTION("Coalescing folds consecutive mergeable commands and respects breakCoalescing()") {
        int val = 0;
        CommandHistory history(16);

        REQUIRE(
            history.execute(std::make_unique<SetValueCommand>(val, 10, "Drag 10", nullptr, /*coalescable=*/true)).ok);
        REQUIRE(
            history.execute(std::make_unique<SetValueCommand>(val, 20, "Drag 20", nullptr, /*coalescable=*/true)).ok);
        REQUIRE(
            history.execute(std::make_unique<SetValueCommand>(val, 30, "Drag 30", nullptr, /*coalescable=*/true)).ok);
        REQUIRE(val == 30);
        REQUIRE(history.undoCount() == 1);
        REQUIRE(history.undoLabel() == "Drag 30");

        // Barrier prevents coalescing the next drag gesture
        history.breakCoalescing();
        REQUIRE(
            history.execute(std::make_unique<SetValueCommand>(val, 40, "Drag 40", nullptr, /*coalescable=*/true)).ok);
        REQUIRE(history.undoCount() == 2);

        REQUIRE(history.undo().ok);
        REQUIRE(val == 30);
        REQUIRE(history.undo().ok);
        REQUIRE(val == 0);
        REQUIRE(history.redo().ok);
        REQUIRE(val == 30);
        REQUIRE(history.redo().ok);
        REQUIRE(val == 40);
    }

    SECTION("Bounded max depth trims oldest entries") {
        int val = 0;
        CommandHistory history(/*maxDepth=*/3);

        for (int i = 1; i <= 5; ++i) {
            REQUIRE(history.execute(std::make_unique<SetValueCommand>(val, i, "Step " + std::to_string(i))).ok);
        }
        REQUIRE(history.undoCount() == 3);
        REQUIRE(history.undoLabel() == "Step 5");

        // Undoing all 3 retained entries walks 5 -> 4 -> 3 -> 2 (Steps 1 & 2 evicted)
        REQUIRE(history.undo().ok);
        REQUIRE(val == 4);
        REQUIRE(history.undo().ok);
        REQUIRE(val == 3);
        REQUIRE(history.undo().ok);
        REQUIRE(val == 2);
        REQUIRE_FALSE(history.canUndo());

        // Dynamic maxDepth shrinkage trims immediately
        REQUIRE(history.redo().ok);
        REQUIRE(history.redo().ok);
        REQUIRE(history.redo().ok);
        REQUIRE(history.undoCount() == 3);
        history.setMaxDepth(1);
        REQUIRE(history.undoCount() == 1);
        REQUIRE(history.undoLabel() == "Step 5");
    }
}

TEST_CASE("CommandRegistry: Registration, schema validation, defaults, and SelectionSet command bus",
          "[command][registry][selection]") {
    SelectionSet selection;
    CommandHistory history;
    CommandRegistry registry;
    int frameCalls = 0;

    // Register selection.set
    CommandDescriptor setDesc;
    setDesc.id = "selection.set";
    setDesc.title = "Set Selection";
    setDesc.description = "Apply a SelectionOp to the active SelectionSet";
    setDesc.riskTier = RiskTier::SessionMutate;
    setDesc.undoable = true;
    setDesc.params = {
        CommandParamSchema{"items", CommandValueType::SelectionItems, true, "Selection items", {}},
        CommandParamSchema{"op", CommandValueType::String, false, "Selection operation", CommandValue("replace")},
        CommandParamSchema{"reveal", CommandValueType::Bool, false, "Reveal in Outliner", CommandValue(false)}};

    REQUIRE(registry.registerCommand(setDesc, [&selection](const CommandArgs& args) -> std::unique_ptr<ICommand> {
        const auto* itemsPtr = getCommandArgSelectionItems(args, "items");
        const std::vector<SelectionItem> items = itemsPtr ? *itemsPtr : std::vector<SelectionItem>{};
        const std::string opStr = getCommandArgString(args, "op", "replace");
        const auto op = selectionOpFromString(opStr);
        if (!op.has_value()) {
            return std::make_unique<CallbackCommand>(
                "selection.set", "Set Selection", RiskTier::SessionMutate,
                [opStr]() { return CommandResult::failure("Invalid op: " + opStr); });
        }
        auto before = std::make_shared<SelectionSet>();
        auto after = std::make_shared<SelectionSet>();
        return std::make_unique<CallbackCommand>(
            "selection.set", "Set Selection (" + opStr + ")", RiskTier::SessionMutate,
            [&selection, items, op = *op, before, after]() {
                *before = selection;
                const bool changed = selection.apply(op, items);
                *after = selection;
                return changed ? CommandResult::success("Selection updated", true)
                               : CommandResult::noOp("Selection unchanged");
            },
            [&selection, before]() {
                selection.setItems(before->items());
                return CommandResult::success("Restored previous selection", true);
            },
            [&selection, after]() {
                selection.setItems(after->items());
                return CommandResult::success("Reapplied selection", true);
            });
    }));

    // Duplicate registration rejected, empty/null rejected
    REQUIRE_FALSE(registry.registerCommand(setDesc, [](const CommandArgs&) { return nullptr; }));
    REQUIRE_FALSE(registry.registerCommand(CommandDescriptor{}, [](const CommandArgs&) { return nullptr; }));
    REQUIRE_FALSE(
        registry.registerCommand(CommandDescriptor{"valid.id", "", "", RiskTier::ReadOnly, false, {}}, nullptr));

    // Register selection.frame (non-undoable ViewportOnly)
    CommandDescriptor frameDesc;
    frameDesc.id = "selection.frame";
    frameDesc.title = "Frame Selection";
    frameDesc.riskTier = RiskTier::ViewportOnly;
    frameDesc.undoable = false;
    REQUIRE(registry.registerCommand(frameDesc, [&frameCalls](const CommandArgs&) {
        return std::make_unique<CallbackCommand>("selection.frame", "Frame Selection", RiskTier::ViewportOnly,
                                                 [&frameCalls]() {
                                                     ++frameCalls;
                                                     return CommandResult::success("Framed", true);
                                                 });
    }));

    // Lookup and deterministic sorted listing
    REQUIRE(registry.size() == 2);
    REQUIRE(registry.hasCommand("selection.set"));
    REQUIRE(registry.findDescriptor("selection.set") != nullptr);
    REQUIRE(registry.findDescriptor("selection.missing") == nullptr);
    const auto listed = registry.listCommands();
    REQUIRE(listed.size() == 2);
    REQUIRE(listed[0].id == "selection.frame");
    REQUIRE(listed[1].id == "selection.set");

    // Schema validation checks
    REQUIRE_FALSE(registry.invoke("selection.unknown", {}, &history).ok);
    REQUIRE_FALSE(registry.invoke("selection.set", {}, &history).ok); // Missing required "items"
    REQUIRE_FALSE(registry.invoke("selection.set", {{"items", "wrong_type"}}, &history).ok);
    REQUIRE(registry.create("selection.set", {}) == nullptr);

    // Invoke selection.set with default op="replace"
    const SelectionItem tall{"/World/Geometry/TallBox", -1};
    const SelectionItem shortBox{"/World/Geometry/ShortBox", -1};
    REQUIRE(registry.invoke("selection.set", {{"items", std::vector<SelectionItem>{tall}}}, &history).ok);
    REQUIRE(selection.items() == std::vector<SelectionItem>{tall});
    REQUIRE(history.undoCount() == 1);

    // Invoke selection.set with op="add"
    REQUIRE(registry.invoke("selection.set", {{"items", std::vector<SelectionItem>{shortBox}}, {"op", "add"}}, &history)
                .ok);
    REQUIRE(selection.items() == std::vector<SelectionItem>{tall, shortBox});
    REQUIRE(history.undoCount() == 2);

    // Non-undoable selection.frame does not affect undo stack
    REQUIRE(registry.invoke("selection.frame", {}, &history).ok);
    REQUIRE(frameCalls == 1);
    REQUIRE(history.undoCount() == 2);

    // Undo / Redo round-trip
    REQUIRE(history.undo().ok);
    REQUIRE(selection.items() == std::vector<SelectionItem>{tall});
    REQUIRE(history.undo().ok);
    REQUIRE(selection.empty());
    REQUIRE(history.redo().ok);
    REQUIRE(selection.items() == std::vector<SelectionItem>{tall});
    REQUIRE(history.redo().ok);
    REQUIRE(selection.items() == std::vector<SelectionItem>{tall, shortBox});

    // Unregister cleans up
    REQUIRE(registry.unregisterCommand("selection.frame"));
    REQUIRE_FALSE(registry.hasCommand("selection.frame"));
    REQUIRE_FALSE(registry.unregisterCommand("selection.frame"));
}

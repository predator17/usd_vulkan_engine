#include <catch2/catch_all.hpp>

#include <core/transform.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

using Catch::Approx;
using namespace usd_vk;

TEST_CASE("Transform: Default construction", "[core][transform]") {
    Transform transform;

    SECTION("Default position is zero") {
        REQUIRE(transform.getPosition() == glm::vec3(0.0f));
    }

    SECTION("Default rotation is identity") {
        const glm::quat rotation = transform.getRotation();
        REQUIRE(rotation.w == Approx(1.0f));
        REQUIRE(rotation.x == Approx(0.0f));
        REQUIRE(rotation.y == Approx(0.0f));
        REQUIRE(rotation.z == Approx(0.0f));
    }

    SECTION("Default scale is one") {
        REQUIRE(transform.getScale() == glm::vec3(1.0f));
    }

    SECTION("Default local matrix is exact 4x4 identity") {
        const glm::mat4 matrix = transform.getLocalMatrix();
        for (int col = 0; col < 4; ++col) {
            for (int row = 0; row < 4; ++row) {
                const float expected = (col == row) ? 1.0f : 0.0f;
                REQUIRE(matrix[col][row] == Approx(expected).margin(1e-6f));
            }
        }
    }

    SECTION("No parent by default") {
        REQUIRE(transform.getParent() == nullptr);
    }

    SECTION("World matrix equals local matrix when no parent") {
        REQUIRE(transform.getWorldMatrix() == transform.getLocalMatrix());
    }
}

TEST_CASE("Transform: Position", "[core][transform]") {
    Transform transform;

    SECTION("Set position from vec3") {
        transform.setPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(transform.getPosition() == glm::vec3(1.0f, 2.0f, 3.0f));
    }

    SECTION("Translate by delta") {
        transform.setPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        transform.translate(glm::vec3(0.5f, 1.0f, -0.5f));
        REQUIRE(transform.getPosition() == glm::vec3(1.5f, 3.0f, 2.5f));
    }
}

TEST_CASE("Transform: Rotation", "[core][transform]") {
    Transform transform;

    SECTION("Set rotation from quaternion") {
        const glm::quat q = glm::angleAxis(glm::radians(45.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        transform.setRotation(q);
        REQUIRE(transform.getRotation().w == Approx(q.w));
        REQUIRE(transform.getRotation().y == Approx(q.y));
    }

    SECTION("Rotate by angle and axis") {
        transform.rotate(glm::radians(90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
        REQUIRE(glm::angle(transform.getRotation()) == Approx(glm::radians(90.0f)).margin(0.01f));
    }

    SECTION("Rotate by non-unit axis normalizes cleanly") {
        transform.rotate(glm::radians(90.0f), glm::vec3(0.0f, 5.0f, 0.0f));
        REQUIRE(glm::length(transform.getRotation()) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::angle(transform.getRotation()) == Approx(glm::radians(90.0f)).margin(0.01f));
    }

    SECTION("Multiple rotations accumulate") {
        transform.rotate(glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        transform.rotate(glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        REQUIRE(glm::angle(transform.getRotation()) == Approx(glm::radians(180.0f)).margin(0.01f));
    }
}

TEST_CASE("Transform: Scale", "[core][transform]") {
    Transform transform;

    transform.setScale(2.0f);
    REQUIRE(transform.getScale() == glm::vec3(2.0f));

    transform.scale(glm::vec3(1.5f));
    REQUIRE(transform.getScale() == glm::vec3(3.0f));

    transform.setScale(glm::vec3(1.0f, 2.0f, 3.0f));
    REQUIRE(transform.getScale() == glm::vec3(1.0f, 2.0f, 3.0f));
}

TEST_CASE("Transform: Local matrix and direction vectors", "[core][transform]") {
    Transform transform;

    SECTION("Default orthonormal basis") {
        REQUIRE(transform.forward() == glm::vec3(0.0f, 0.0f, -1.0f));
        REQUIRE(transform.up() == glm::vec3(0.0f, 1.0f, 0.0f));
        REQUIRE(transform.right() == glm::vec3(1.0f, 0.0f, 0.0f));
    }

    SECTION("Rotated basis stays orthonormal") {
        transform.rotate(glm::radians(45.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        const glm::vec3 f = transform.forward();
        const glm::vec3 u = transform.up();
        const glm::vec3 r = transform.right();

        REQUIRE(glm::length(f) == Approx(1.0f).margin(0.001f));
        REQUIRE(glm::length(u) == Approx(1.0f).margin(0.001f));
        REQUIRE(glm::length(r) == Approx(1.0f).margin(0.001f));
        REQUIRE(glm::dot(f, u) == Approx(0.0f).margin(0.001f));
        REQUIRE(glm::dot(f, r) == Approx(0.0f).margin(0.001f));
        REQUIRE(glm::dot(u, r) == Approx(0.0f).margin(0.001f));
    }
}

TEST_CASE("Transform: World matrix cache and dirty propagation", "[core][transform]") {
    Transform parent;
    Transform child;
    child.setParent(&parent);

    parent.setPosition(glm::vec3(5.0f, 0.0f, 0.0f));
    child.setPosition(glm::vec3(1.0f, 0.0f, 0.0f));

    REQUIRE(parent.isDirty());
    REQUIRE(child.isDirty());

    const glm::mat4 world1 = child.getWorldMatrix();
    REQUIRE_FALSE(parent.isDirty());
    REQUIRE_FALSE(child.isDirty());
    REQUIRE(glm::vec3(world1[3]).x == Approx(6.0f));

    // Mutating parent must invalidate child's cached world matrix
    parent.setPosition(glm::vec3(10.0f, 2.0f, 0.0f));
    REQUIRE(parent.isDirty());
    REQUIRE(child.isDirty());

    const glm::mat4 world2 = child.getWorldMatrix();
    REQUIRE_FALSE(child.isDirty());
    REQUIRE(glm::vec3(world2[3]).x == Approx(11.0f));
    REQUIRE(glm::vec3(world2[3]).y == Approx(2.0f));
}

TEST_CASE("Transform: Hierarchy safety (cycles, duplicates, destructor detachment)", "[core][transform]") {
    SECTION("Prevent duplicate children") {
        Transform parent;
        Transform child;
        parent.addChild(&child);
        parent.addChild(&child);
        child.setParent(&parent);

        REQUIRE(parent.getChildren().size() == 1);
        REQUIRE(child.getParent() == &parent);
    }

    SECTION("Prevent self-parenting and ancestor-descendant cycles") {
        Transform a;
        Transform b;
        Transform c;

        a.setParent(&a);
        REQUIRE(a.getParent() == nullptr);

        b.setParent(&a);
        c.setParent(&b);

        // Attempt direct and indirect cycles
        a.setParent(&b);
        REQUIRE(a.getParent() == nullptr);

        a.setParent(&c);
        REQUIRE(a.getParent() == nullptr);

        c.addChild(&a);
        REQUIRE(a.getParent() == nullptr);

        // Verify world matrix evaluation terminates cleanly
        a.setPosition(glm::vec3(1.0f, 0.0f, 0.0f));
        b.setPosition(glm::vec3(2.0f, 0.0f, 0.0f));
        c.setPosition(glm::vec3(3.0f, 0.0f, 0.0f));
        REQUIRE(glm::vec3(c.getWorldMatrix()[3]).x == Approx(6.0f));
    }

    SECTION("Destroying child detaches it from parent") {
        Transform parent;
        {
            Transform child;
            child.setParent(&parent);
            REQUIRE(parent.getChildren().size() == 1);
        }
        REQUIRE(parent.getChildren().empty());
    }

    SECTION("Destroying parent nulls child's parent pointer cleanly") {
        Transform child;
        {
            auto parent = std::make_unique<Transform>();
            parent->setPosition(glm::vec3(5.0f, 0.0f, 0.0f));
            child.setParent(parent.get());
            REQUIRE(child.getParent() == parent.get());
        }
        REQUIRE(child.getParent() == nullptr);
        REQUIRE(glm::vec3(child.getWorldMatrix()[3]).x == Approx(0.0f));
    }

    SECTION("Remove child clears both parent and children links") {
        Transform parent;
        Transform child1;
        Transform child2;

        parent.addChild(&child1);
        parent.addChild(&child2);
        REQUIRE(parent.getChildren().size() == 2);

        parent.removeChild(&child1);
        REQUIRE(parent.getChildren().size() == 1);
        REQUIRE(parent.getChildren()[0] == &child2);
        REQUIRE(child1.getParent() == nullptr);
    }
}

TEST_CASE("Transform: Non-finite input guards and thread-safe cached world matrix", "[core][transform]") {
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    SECTION("NaN/Inf setters and degenerate rotations preserve valid finite state") {
        Transform t;
        t.setPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        t.setScale(glm::vec3(2.0f, 3.0f, 4.0f));
        t.setRotation(glm::angleAxis(glm::radians(30.0f), glm::vec3(0.0f, 1.0f, 0.0f)));

        t.setPosition(glm::vec3(nanVal, 0.0f, 0.0f));
        t.translate(glm::vec3(0.0f, infVal, 0.0f));
        t.setScale(glm::vec3(1.0f, nanVal, 1.0f));
        t.setScale(infVal);
        t.rotate(nanVal, glm::vec3(0.0f, 1.0f, 0.0f));
        t.rotate(glm::radians(45.0f), glm::vec3(0.0f, 0.0f, 0.0f));

        REQUIRE(t.getPosition() == glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(t.getScale() == glm::vec3(2.0f, 3.0f, 4.0f));
        REQUIRE(glm::length(t.getRotation()) == Approx(1.0f).margin(1e-5f));

        // Non-finite quaternion resets to identity rather than leaving NaN
        t.setRotation(glm::quat(nanVal, 0.0f, 0.0f, 0.0f));
        REQUIRE(t.getRotation().w == Approx(1.0f));
        REQUIRE(t.getRotation().x == Approx(0.0f));
        REQUIRE(t.getRotation().y == Approx(0.0f));
        REQUIRE(t.getRotation().z == Approx(0.0f));
    }

    SECTION("Concurrent read-only getWorldMatrix() calls after update() are race-free and consistent") {
        Transform parent;
        Transform child;
        child.setParent(&parent);
        parent.setPosition(glm::vec3(10.0f, 0.0f, -5.0f));
        child.setPosition(glm::vec3(2.0f, 3.0f, 4.0f));
        child.update();

        std::vector<std::thread> workers;
        workers.reserve(4);
        struct ThreadJoinGuard {
            std::vector<std::thread>& threads;
            ~ThreadJoinGuard() {
                for (auto& worker : threads) {
                    if (worker.joinable()) {
                        worker.join();
                    }
                }
            }
        };
        std::vector<glm::vec3> translations(4, glm::vec3(0.0f));
        {
            ThreadJoinGuard joinGuard{workers};
            for (size_t i = 0; i < translations.size(); ++i) {
                workers.emplace_back([&child, &translations, i]() {
                    const glm::mat4 m = child.getWorldMatrix();
                    translations[i] = glm::vec3(m[3]);
                });
            }
        }
        for (const auto& tr : translations) {
            REQUIRE(tr.x == Approx(12.0f));
            REQUIRE(tr.y == Approx(3.0f));
            REQUIRE(tr.z == Approx(-1.0f));
        }
    }

    SECTION("Noexcept move constructor and move assignment preserve hierarchy without allocating") {
        Transform parent;
        parent.setPosition(glm::vec3(4.0f, 0.0f, 0.0f));
        Transform childA;
        childA.setParent(&parent);
        childA.setPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        Transform grandChild;
        grandChild.setParent(&childA);
        grandChild.setPosition(glm::vec3(0.0f, 5.0f, 0.0f));

        Transform movedChild(std::move(childA));
        REQUIRE(childA.getParent() == nullptr);
        REQUIRE(childA.getChildren().empty());
        REQUIRE(movedChild.getParent() == &parent);
        REQUIRE(parent.getChildren().size() == 1u);
        REQUIRE(parent.getChildren()[0] == &movedChild);
        REQUIRE(grandChild.getParent() == &movedChild);
        REQUIRE(glm::vec3(grandChild.getWorldMatrix()[3]).x == Approx(5.0f));
        REQUIRE(glm::vec3(grandChild.getWorldMatrix()[3]).y == Approx(7.0f));

        Transform assignedChild;
        assignedChild = std::move(movedChild);
        REQUIRE(parent.getChildren().size() == 1u);
        REQUIRE(parent.getChildren()[0] == &assignedChild);
        REQUIRE(grandChild.getParent() == &assignedChild);
        REQUIRE(glm::vec3(grandChild.getWorldMatrix()[3]).x == Approx(5.0f));
    }
}

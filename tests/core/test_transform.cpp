#include <catch2/catch_all.hpp>

#include <core/transform.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <memory>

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

    SECTION("Default local matrix is identity") {
        const glm::mat4 matrix = transform.getLocalMatrix();
        REQUIRE(matrix[0][0] == Approx(1.0f));
        REQUIRE(matrix[1][1] == Approx(1.0f));
        REQUIRE(matrix[2][2] == Approx(1.0f));
        REQUIRE(matrix[3][3] == Approx(1.0f));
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

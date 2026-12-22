#include <catch2/catch_all.hpp>

#include <core/bounds.hpp>
#include <glm/glm.hpp>

#include <cmath>
#include <limits>
#include <vector>

using Catch::Approx;
using namespace usd_vk;

TEST_CASE("Bounds: Default construction", "[core][bounds]") {
    Bounds bounds;

    SECTION("Initial bounds are not valid") {
        REQUIRE_FALSE(bounds.isValid());
    }

    SECTION("Initial center is zero for invalid bounds") {
        REQUIRE(bounds.getCenter() == glm::vec3(0.0f));
    }

    SECTION("Initial size is zero (not -inf) for invalid bounds") {
        const glm::vec3 size = bounds.getSize();
        REQUIRE(size == glm::vec3(0.0f));
        REQUIRE(std::isfinite(size.x));
        REQUIRE(std::isfinite(size.y));
        REQUIRE(std::isfinite(size.z));
    }

    SECTION("Initial radius is zero for invalid bounds") {
        REQUIRE(bounds.getRadius() == 0.0f);
    }
}

TEST_CASE("Bounds: Compute from vertices", "[core][bounds]") {
    Bounds bounds;

    SECTION("Single vertex") {
        std::vector<glm::vec3> vertices = {{1.0f, 2.0f, 3.0f}};
        bounds.computeFromVertices(vertices);

        REQUIRE(bounds.isValid());
        REQUIRE(bounds.getMin() == glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(bounds.getMax() == glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(bounds.getCenter() == glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(bounds.getSize() == glm::vec3(0.0f));
        REQUIRE(bounds.getRadius() == 0.0f);
    }

    SECTION("Multiple vertices forming a cube") {
        std::vector<glm::vec3> vertices = {
            {-1.0f, -1.0f, -1.0f},
            { 1.0f, -1.0f, -1.0f},
            {-1.0f,  1.0f, -1.0f},
            { 1.0f,  1.0f, -1.0f},
            {-1.0f, -1.0f,  1.0f},
            { 1.0f, -1.0f,  1.0f},
            {-1.0f,  1.0f,  1.0f},
            { 1.0f,  1.0f,  1.0f}
        };
        bounds.computeFromVertices(vertices);

        REQUIRE(bounds.getMin() == glm::vec3(-1.0f, -1.0f, -1.0f));
        REQUIRE(bounds.getMax() == glm::vec3(1.0f, 1.0f, 1.0f));
        REQUIRE(bounds.getCenter() == glm::vec3(0.0f, 0.0f, 0.0f));
        REQUIRE(bounds.getSize() == glm::vec3(2.0f, 2.0f, 2.0f));
        REQUIRE(bounds.getRadius() == Approx(std::sqrt(3.0f)));
    }

    SECTION("Asymmetric bounds") {
        std::vector<glm::vec3> vertices = {
            {0.0f, 0.0f, 0.0f},
            {5.0f, 0.0f, 0.0f},
            {0.0f, 3.0f, 0.0f},
            {0.0f, 0.0f, 2.0f}
        };
        bounds.computeFromVertices(vertices);

        REQUIRE(bounds.getMin() == glm::vec3(0.0f, 0.0f, 0.0f));
        REQUIRE(bounds.getMax() == glm::vec3(5.0f, 3.0f, 2.0f));
        REQUIRE(bounds.getCenter() == glm::vec3(2.5f, 1.5f, 1.0f));
        REQUIRE(bounds.getSize() == glm::vec3(5.0f, 3.0f, 2.0f));
    }

    SECTION("Empty vertex list") {
        std::vector<glm::vec3> vertices;
        bounds.computeFromVertices(vertices);

        REQUIRE_FALSE(bounds.isValid());
        REQUIRE(bounds.getMin() == glm::vec3(0.0f));
        REQUIRE(bounds.getMax() == glm::vec3(0.0f));
        REQUIRE(bounds.getSize() == glm::vec3(0.0f));
        REQUIRE(bounds.getCenter() == glm::vec3(0.0f));
    }
}

TEST_CASE("Bounds: Contains point", "[core][bounds]") {
    Bounds bounds;
    std::vector<glm::vec3> vertices = {
        {-1.0f, -1.0f, -1.0f},
        { 1.0f,  1.0f,  1.0f}
    };
    bounds.computeFromVertices(vertices);

    SECTION("Center point is contained") {
        REQUIRE(bounds.contains(glm::vec3(0.0f, 0.0f, 0.0f)));
    }

    SECTION("Corner points are contained") {
        REQUIRE(bounds.contains(glm::vec3(-1.0f, -1.0f, -1.0f)));
        REQUIRE(bounds.contains(glm::vec3(1.0f, 1.0f, 1.0f)));
    }

    SECTION("Face centers are contained") {
        REQUIRE(bounds.contains(glm::vec3(0.0f, 0.0f, 1.0f)));
        REQUIRE(bounds.contains(glm::vec3(0.0f, 1.0f, 0.0f)));
        REQUIRE(bounds.contains(glm::vec3(1.0f, 0.0f, 0.0f)));
    }

    SECTION("Points outside are not contained") {
        REQUIRE_FALSE(bounds.contains(glm::vec3(2.0f, 0.0f, 0.0f)));
        REQUIRE_FALSE(bounds.contains(glm::vec3(0.0f, 2.0f, 0.0f)));
        REQUIRE_FALSE(bounds.contains(glm::vec3(0.0f, 0.0f, 2.0f)));
        REQUIRE_FALSE(bounds.contains(glm::vec3(-2.0f, -2.0f, -2.0f)));
    }

    SECTION("Boundary points are contained") {
        REQUIRE(bounds.contains(glm::vec3(-1.0f, 0.0f, 0.0f)));
        REQUIRE(bounds.contains(glm::vec3(1.0f, 0.0f, 0.0f)));
    }
}

TEST_CASE("Bounds: Intersects other bounds", "[core][bounds]") {
    Bounds bounds1;
    std::vector<glm::vec3> vertices1 = {
        {-1.0f, -1.0f, -1.0f},
        { 1.0f,  1.0f,  1.0f}
    };
    bounds1.computeFromVertices(vertices1);

    SECTION("Overlapping bounds intersect") {
        Bounds bounds2;
        std::vector<glm::vec3> vertices2 = {
            {0.0f, 0.0f, 0.0f},
            {2.0f, 2.0f, 2.0f}
        };
        bounds2.computeFromVertices(vertices2);

        REQUIRE(bounds1.intersects(bounds2));
        REQUIRE(bounds2.intersects(bounds1));
    }

    SECTION("Contained bounds intersect") {
        Bounds bounds2;
        std::vector<glm::vec3> vertices2 = {
            {-0.5f, -0.5f, -0.5f},
            {0.5f, 0.5f, 0.5f}
        };
        bounds2.computeFromVertices(vertices2);

        REQUIRE(bounds1.intersects(bounds2));
        REQUIRE(bounds2.intersects(bounds1));
    }

    SECTION("Adjacent bounds intersect (touching)") {
        Bounds bounds2;
        std::vector<glm::vec3> vertices2 = {
            {1.0f, 1.0f, 1.0f},
            {2.0f, 2.0f, 2.0f}
        };
        bounds2.computeFromVertices(vertices2);

        REQUIRE(bounds1.intersects(bounds2));
    }

    SECTION("Non-overlapping bounds don't intersect") {
        Bounds bounds2;
        std::vector<glm::vec3> vertices2 = {
            {2.0f, 2.0f, 2.0f},
            {3.0f, 3.0f, 3.0f}
        };
        bounds2.computeFromVertices(vertices2);

        REQUIRE_FALSE(bounds1.intersects(bounds2));
        REQUIRE_FALSE(bounds2.intersects(bounds1));
    }

    SECTION("Separated on one axis don't intersect") {
        Bounds bounds2;
        std::vector<glm::vec3> vertices2 = {
            {-1.0f, -1.0f, 2.0f},
            { 1.0f,  1.0f, 3.0f}  // Overlaps X/Y, separated on Z ([2, 3] vs [-1, 1])
        };
        bounds2.computeFromVertices(vertices2);

        REQUIRE_FALSE(bounds1.intersects(bounds2));
        REQUIRE_FALSE(bounds2.intersects(bounds1));
    }
}

TEST_CASE("Bounds: Radius calculation", "[core][bounds]") {
    Bounds bounds;

    SECTION("Unit cube radius") {
        std::vector<glm::vec3> vertices = {
            {0.0f, 0.0f, 0.0f},
            {1.0f, 1.0f, 1.0f}
        };
        bounds.computeFromVertices(vertices);

        const float expectedRadius = std::sqrt(0.75f);
        REQUIRE(bounds.getRadius() == Approx(expectedRadius));
    }

    SECTION("Sphere-like bounds") {
        std::vector<glm::vec3> vertices = {
            {0.0f, 0.0f, 0.0f},
            {2.0f, 0.0f, 0.0f},
            {0.0f, 2.0f, 0.0f},
            {0.0f, 0.0f, 2.0f}
        };
        bounds.computeFromVertices(vertices);

        const float expectedRadius = std::sqrt(3.0f);
        REQUIRE(bounds.getRadius() == Approx(expectedRadius));
    }
}

TEST_CASE("Bounds: Negative coordinates", "[core][bounds]") {
    Bounds bounds;
    std::vector<glm::vec3> vertices = {
        {-5.0f, -3.0f, -2.0f},
        {-1.0f, -1.0f, -1.0f}
    };
    bounds.computeFromVertices(vertices);

    REQUIRE(bounds.getMin() == glm::vec3(-5.0f, -3.0f, -2.0f));
    REQUIRE(bounds.getMax() == glm::vec3(-1.0f, -1.0f, -1.0f));
    REQUIRE(bounds.getCenter() == glm::vec3(-3.0f, -2.0f, -1.5f));
    REQUIRE(bounds.contains(glm::vec3(-3.0f, -2.0f, -1.5f)));
    REQUIRE_FALSE(bounds.contains(glm::vec3(0.0f, 0.0f, 0.0f)));
}

TEST_CASE("Bounds: Large values", "[core][bounds]") {
    Bounds bounds;
    std::vector<glm::vec3> vertices = {
        {-1000.0f, -2000.0f, -3000.0f},
        { 1000.0f,  2000.0f,  3000.0f}
    };
    bounds.computeFromVertices(vertices);

    REQUIRE(bounds.getCenter() == glm::vec3(0.0f, 0.0f, 0.0f));
    REQUIRE(bounds.getRadius() == Approx(std::sqrt(1000.0f * 1000.0f + 2000.0f * 2000.0f + 3000.0f * 3000.0f)));
}

TEST_CASE("Bounds: Single dimension", "[core][bounds]") {
    Bounds bounds;

    SECTION("Line on X-axis") {
        std::vector<glm::vec3> vertices = {
            {-5.0f, 0.0f, 0.0f},
            { 5.0f, 0.0f, 0.0f}
        };
        bounds.computeFromVertices(vertices);

        REQUIRE(bounds.getMin() == glm::vec3(-5.0f, 0.0f, 0.0f));
        REQUIRE(bounds.getMax() == glm::vec3(5.0f, 0.0f, 0.0f));
        REQUIRE(bounds.getRadius() == Approx(5.0f));
    }

    SECTION("Line on Y-axis") {
        std::vector<glm::vec3> vertices = {
            {0.0f, -10.0f, 0.0f},
            {0.0f,  10.0f, 0.0f}
        };
        bounds.computeFromVertices(vertices);

        REQUIRE(bounds.getCenter() == glm::vec3(0.0f, 0.0f, 0.0f));
        REQUIRE(bounds.getRadius() == Approx(10.0f));
    }
}

TEST_CASE("Bounds: NaN/Inf sanitization and extreme FLT_MAX overflow safety", "[core][bounds]") {
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    SECTION("Non-finite vertices and expand() points are ignored") {
        Bounds bounds;
        bounds.computeFromVertices({
            {nanVal, 0.0f, 0.0f},
            {1.0f, 2.0f, 3.0f},
            {0.0f, infVal, 0.0f},
            {5.0f, 6.0f, 7.0f},
            {0.0f, 0.0f, -infVal},
        });
        REQUIRE(bounds.isValid());
        REQUIRE(bounds.getMin() == glm::vec3(1.0f, 2.0f, 3.0f));
        REQUIRE(bounds.getMax() == glm::vec3(5.0f, 6.0f, 7.0f));

        bounds.expand(glm::vec3(nanVal, 100.0f, 0.0f));
        bounds.expand(glm::vec3(infVal, 0.0f, 0.0f));
        REQUIRE(bounds.getMax() == glm::vec3(5.0f, 6.0f, 7.0f));
        REQUIRE_FALSE(bounds.contains(glm::vec3(nanVal, 3.0f, 4.0f)));
    }

    SECTION("All-non-finite vertex list leaves bounds invalid") {
        Bounds bounds;
        bounds.computeFromVertices({{nanVal, nanVal, nanVal}, {infVal, 0.0f, -infVal}});
        REQUIRE_FALSE(bounds.isValid());
        REQUIRE(bounds.getCenter() == glm::vec3(0.0f));
        REQUIRE(bounds.getSize() == glm::vec3(0.0f));
        REQUIRE(bounds.getRadius() == 0.0f);
    }

    SECTION("Extreme symmetric bounds near FLT_MAX do not overflow center/size/radius") {
        const float big = std::numeric_limits<float>::max() * 0.75f;
        Bounds bounds;
        bounds.expand(glm::vec3(-big, -big, -big));
        bounds.expand(glm::vec3(+big, +big, +big));

        REQUIRE(bounds.isValid());
        const glm::vec3 center = bounds.getCenter();
        const glm::vec3 size   = bounds.getSize();
        const float radius     = bounds.getRadius();
        REQUIRE(std::isfinite(center.x));
        REQUIRE(std::isfinite(center.y));
        REQUIRE(std::isfinite(center.z));
        REQUIRE(center.x == Approx(0.0f));
        REQUIRE(std::isfinite(size.x));
        REQUIRE(std::isfinite(size.y));
        REQUIRE(std::isfinite(size.z));
        REQUIRE(std::isfinite(radius));
        REQUIRE(radius > 0.0f);
    }
}

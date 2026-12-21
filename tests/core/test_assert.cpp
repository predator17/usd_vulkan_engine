#include <catch2/catch_all.hpp>

#include <core/assert.hpp>

#include <stdexcept>
#include <string>

TEST_CASE("Assert: USD_TRUE passes for truthy expressions", "[core][assert]") {
    SECTION("Literal true") {
        REQUIRE_NOTHROW(USD_TRUE(true));
    }

    SECTION("True comparison expression") {
        const int a = 5;
        const int b = 10;
        REQUIRE_NOTHROW(USD_TRUE(a < b));
        REQUIRE_NOTHROW(USD_TRUE(a + b == 15));
    }

    SECTION("Non-null pointer") {
        int value = 42;
        int* ptr = &value;
        REQUIRE_NOTHROW(USD_TRUE(ptr != nullptr));
        REQUIRE_NOTHROW(USD_TRUE(ptr));
    }
}

TEST_CASE("Assert: USD_TRUE throws std::runtime_error on failure", "[core][assert]") {
    SECTION("Literal false throws with expression and location") {
        try {
            USD_TRUE(false);
            FAIL("Expected USD_TRUE(false) to throw std::runtime_error");
        } catch (const std::runtime_error& ex) {
            const std::string msg = ex.what();
            REQUIRE(msg.find("Assertion failed:") != std::string::npos);
            REQUIRE(msg.find("false") != std::string::npos);
            REQUIRE(msg.find("test_assert.cpp") != std::string::npos);
        }
    }

    SECTION("Failing comparison includes stringified expression") {
        const int x = 3;
        const int y = 7;
        try {
            USD_TRUE(x > y);
            FAIL("Expected USD_TRUE(x > y) to throw std::runtime_error");
        } catch (const std::runtime_error& ex) {
            const std::string msg = ex.what();
            REQUIRE(msg.find("x > y") != std::string::npos);
            REQUIRE(msg.find("test_assert.cpp") != std::string::npos);
        }
    }

    SECTION("Null pointer throws") {
        int* ptr = nullptr;
        REQUIRE_THROWS_AS(USD_TRUE(ptr != nullptr), std::runtime_error);
        REQUIRE_THROWS_AS(USD_TRUE(ptr), std::runtime_error);
    }
}

TEST_CASE("Assert: USD_FALSE passes for falsy expressions", "[core][assert]") {
    SECTION("Literal false") {
        REQUIRE_NOTHROW(USD_FALSE(false));
    }

    SECTION("False comparison expression") {
        const int a = 5;
        const int b = 10;
        REQUIRE_NOTHROW(USD_FALSE(a > b));
        REQUIRE_NOTHROW(USD_FALSE(a == b));
    }

    SECTION("Null pointer") {
        int* ptr = nullptr;
        REQUIRE_NOTHROW(USD_FALSE(ptr != nullptr));
        REQUIRE_NOTHROW(USD_FALSE(ptr));
    }
}

TEST_CASE("Assert: USD_FALSE throws std::runtime_error on failure", "[core][assert]") {
    SECTION("Literal true throws with expression and location") {
        try {
            USD_FALSE(true);
            FAIL("Expected USD_FALSE(true) to throw std::runtime_error");
        } catch (const std::runtime_error& ex) {
            const std::string msg = ex.what();
            REQUIRE(msg.find("Assertion failed:") != std::string::npos);
            REQUIRE(msg.find("true") != std::string::npos);
            REQUIRE(msg.find("test_assert.cpp") != std::string::npos);
        }
    }

    SECTION("Truthy expression includes stringified expression") {
        const int count = 4;
        try {
            USD_FALSE(count == 4);
            FAIL("Expected USD_FALSE(count == 4) to throw std::runtime_error");
        } catch (const std::runtime_error& ex) {
            const std::string msg = ex.what();
            REQUIRE(msg.find("count == 4") != std::string::npos);
            REQUIRE(msg.find("test_assert.cpp") != std::string::npos);
        }
    }
}

TEST_CASE("Assert: Direct usd_vk::Assert::assertTrue and usd_vk::Assert::assertFalse calls", "[core][assert]") {
    REQUIRE_NOTHROW(usd_vk::Assert::assertTrue(true, "ok", "file.cpp", 10));
    REQUIRE_NOTHROW(usd_vk::Assert::assertFalse(false, "ok", "file.cpp", 20));

    try {
        usd_vk::Assert::assertTrue(false, "custom_expr", "custom_file.cpp", 123);
        FAIL("Expected usd_vk::Assert::assertTrue to throw");
    } catch (const std::runtime_error& ex) {
        const std::string msg = ex.what();
        REQUIRE(msg.find("custom_expr") != std::string::npos);
        REQUIRE(msg.find("custom_file.cpp:123") != std::string::npos);
    }

    try {
        usd_vk::Assert::assertFalse(true, "bad_flag", "other.cpp", 456);
        FAIL("Expected usd_vk::Assert::assertFalse to throw");
    } catch (const std::runtime_error& ex) {
        const std::string msg = ex.what();
        REQUIRE(msg.find("bad_flag") != std::string::npos);
        REQUIRE(msg.find("other.cpp:456") != std::string::npos);
    }
}

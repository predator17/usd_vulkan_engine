#include "assert.hpp"

#include <sstream>

namespace usd_vk::Assert {

void assertTrue(bool condition, const char* expr, const char* file, int line) {
    if (!condition) {
        std::ostringstream oss;
        oss << "Assertion failed: " << (expr ? expr : "<null>")
            << " at " << (file ? file : "<unknown>") << ":" << line;
        throw std::runtime_error(oss.str());
    }
}

void assertFalse(bool condition, const char* expr, const char* file, int line) {
    if (condition) {
        std::ostringstream oss;
        oss << "Assertion failed: !(" << (expr ? expr : "<null>") << ")"
            << " at " << (file ? file : "<unknown>") << ":" << line;
        throw std::runtime_error(oss.str());
    }
}

} // namespace usd_vk::Assert

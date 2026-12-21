#pragma once

#include <stdexcept>
#include <string>

namespace Assert {

void assertTrue(bool condition, const char* expr, const char* file, int line);
void assertFalse(bool condition, const char* expr, const char* file, int line);

} // namespace Assert

#define USD_TRUE(x) ::Assert::assertTrue(static_cast<bool>(x), #x, __FILE__, __LINE__)
#define USD_FALSE(x) ::Assert::assertFalse(static_cast<bool>(x), #x, __FILE__, __LINE__)

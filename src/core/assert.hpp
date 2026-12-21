#pragma once

#include <stdexcept>
#include <string>

namespace usd_vk::Assert {

void assertTrue(bool condition, const char* expr, const char* file, int line);
void assertFalse(bool condition, const char* expr, const char* file, int line);

} // namespace usd_vk::Assert

#define USD_TRUE(x) ::usd_vk::Assert::assertTrue(static_cast<bool>(x), #x, __FILE__, __LINE__)
#define USD_FALSE(x) ::usd_vk::Assert::assertFalse(static_cast<bool>(x), #x, __FILE__, __LINE__)

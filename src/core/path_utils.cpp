#include "path_utils.hpp"

#include <cctype>
#include <cstdlib>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace usd_vk {

std::filesystem::path getExecutablePath() {
    std::error_code ec;
#if defined(_WIN32)
    std::vector<char> buf(MAX_PATH, '\0');
    DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (len > 0 && len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, '\0');
        len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::string(buf.data(), len));
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            std::filesystem::path rawPath(buf.c_str());
            std::filesystem::path canonical = std::filesystem::weakly_canonical(rawPath, ec);
            return ec ? rawPath : canonical;
        }
    }
#elif defined(__linux__)
    std::filesystem::path selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe;
    }
#endif
    return {};
}

std::filesystem::path getExecutableDirectory() {
    std::filesystem::path exePath = getExecutablePath();
    return exePath.empty() ? std::filesystem::path{} : exePath.parent_path();
}

std::optional<std::string> getEnvVar(const char* name) {
    if (!name || name[0] == '\0') {
        return std::nullopt;
    }
#if defined(_MSC_VER)
    char* raw = nullptr;
    size_t len = 0;
    if (_dupenv_s(&raw, &len, name) != 0 || raw == nullptr) {
        return std::nullopt;
    }
    std::string value(raw);
    std::free(raw);
    if (value.empty()) {
        return std::nullopt;
    }
    return value;
#else
    const char* raw = std::getenv(name);
    if (!raw || raw[0] == '\0') {
        return std::nullopt;
    }
    return std::string(raw);
#endif
}

std::string toLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

} // namespace usd_vk

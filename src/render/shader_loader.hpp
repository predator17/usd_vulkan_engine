#pragma once

#include "render/shader.hpp"

#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace usd_vk {

/**
 * @brief Locate a SPIR-V or GLSL shader file relative to the executable directory,
 *        its ancestor build/source roots, or the current working directory.
 *
 * Never relies on hardcoded build preset directory names.
 */
[[nodiscard]] std::filesystem::path resolveShaderFile(std::string_view relPath);

/**
 * @brief Read and validate a SPIR-V binary file (checks 4-byte alignment and 0x07230203 magic).
 */
[[nodiscard]] bool readSpirvBinary(const std::filesystem::path& path, std::vector<uint32_t>& outCode);

/**
 * @brief Create a `vk::ShaderModule` from validated SPIR-V words.
 */
[[nodiscard]] vk::ShaderModule createShaderModuleFromSpirv(vk::Device device,
                                                           std::span<const uint32_t> spirv);

/**
 * @brief Load a `vk::ShaderModule` preferring pre-compiled SPIR-V (`relSpvPath`) with
 *        automatic fallback to in-process GLSL compilation via `ShaderCompiler` (`relGlslPath`).
 */
[[nodiscard]] vk::ShaderModule loadShaderModule(vk::Device device,
                                                std::string_view relGlslPath,
                                                std::string_view relSpvPath,
                                                Shader::Stage stage,
                                                std::string_view logTag = "ShaderLoader");

} // namespace usd_vk

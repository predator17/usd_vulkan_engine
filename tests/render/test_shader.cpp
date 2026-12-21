#include <catch2/catch_all.hpp>
#include <test_common.hpp>
#include <render/vulkan_context.hpp>
#include <render/shader.hpp>
#include <render/shader_compiler.hpp>
#include "glfw_test_fixture.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

using usd_vk::Shader;
using usd_vk::ShaderCompiler;
using usd_vk::VulkanContext;

TEST_CASE("Shader: Default construction and stage utilities", "[render][vulkan][shader]") {
    Shader shader;

    REQUIRE_FALSE(shader.isInitialized());
    REQUIRE(shader.getModule() == vk::ShaderModule());
    REQUIRE(shader.getPath().empty());
    REQUIRE_FALSE(shader.isGLSL());

    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::Vertex)) == ".vert");
    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::Fragment)) == ".frag");
    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::Geometry)) == ".geom");
    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::TessControl)) == ".tesc");
    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::TessEvaluation)) == ".tese");
    REQUIRE(std::string(Shader::getStageExtension(Shader::Stage::Compute)) == ".comp");

    REQUIRE(std::string(Shader::getStageName(Shader::Stage::Vertex)) == "vertex");
    REQUIRE(std::string(Shader::getStageName(Shader::Stage::Fragment)) == "fragment");
    REQUIRE(std::string(Shader::getStageName(Shader::Stage::Geometry)) == "geometry");
    REQUIRE(std::string(Shader::getStageName(Shader::Stage::TessControl)) == "tess_control");
    REQUIRE(std::string(Shader::getStageName(Shader::Stage::TessEvaluation)) == "tess_evaluation");
    REQUIRE(std::string(Shader::getStageName(Shader::Stage::Compute)) == "compute");
}

TEST_CASE("ShaderCompiler: In-process shaderc compilation (#version 450, errors, #include, GL_EXT_ray_query #version 460)",
          "[render][vulkan][shader][shaderc]") {
    REQUIRE(ShaderCompiler::isCompilerAvailable());

    SECTION("Compile basic.vert and basic.frag directly from source files") {
        std::string vertPath = Shader::resolveShaderPath("src/shaders/basic.vert");
        std::string fragPath = Shader::resolveShaderPath("src/shaders/basic.frag");

        auto vertRes = ShaderCompiler::compileGLSLFile(vertPath, Shader::Stage::Vertex);
        INFO("vert error: " << vertRes.errorMessage);
        REQUIRE(vertRes.success);
        REQUIRE_FALSE(vertRes.spirvCode.empty());
        REQUIRE(vertRes.spirvCode[0] == 0x07230203u);

        auto fragRes = ShaderCompiler::compileGLSLFile(fragPath, Shader::Stage::Fragment);
        INFO("frag error: " << fragRes.errorMessage);
        REQUIRE(fragRes.success);
        REQUIRE_FALSE(fragRes.spirvCode.empty());
        REQUIRE(fragRes.spirvCode[0] == 0x07230203u);
    }

    SECTION("Syntax error returns diagnostics") {
        const std::string badGlsl = "#version 450\nvoid main() { undeclared_symbol = 42; }\n";
        auto res = ShaderCompiler::compileGLSL(badGlsl, Shader::Stage::Vertex, "bad.vert");
        REQUIRE_FALSE(res.success);
        REQUIRE_FALSE(res.errorMessage.empty());
        REQUIRE(res.spirvCode.empty());
    }

    SECTION("GLSL #include resolution works via shaderc IncluderInterface") {
        namespace fs = std::filesystem;
        fs::path tmpDir = fs::temp_directory_path() / "usd_vk_shaderc_include_test";
        std::error_code ec;
        fs::create_directories(tmpDir, ec);

        fs::path headerPath = tmpDir / "common_math.glsl";
        {
            std::ofstream out(headerPath);
            out << "vec4 makeTestColor() { return vec4(0.25, 0.5, 0.75, 1.0); }\n";
        }

        fs::path shaderPath = tmpDir / "test_inc.frag";
        {
            std::ofstream out(shaderPath);
            out << "#version 450\n"
                << "#include \"common_math.glsl\"\n"
                << "layout(location = 0) out vec4 outColor;\n"
                << "void main() { outColor = makeTestColor(); }\n";
        }

        auto res = ShaderCompiler::compileGLSLFile(shaderPath.string(), Shader::Stage::Fragment);
        INFO("include error: " << res.errorMessage);
        REQUIRE(res.success);
        REQUIRE(res.spirvCode[0] == 0x07230203u);

        fs::remove_all(tmpDir, ec);
    }

    SECTION("GL_EXT_ray_query #version 460 compute shader probe (Vulkan 1.3 / SPIR-V 1.6)") {
        const std::string rayQueryComp = R"(
#version 460
#extension GL_EXT_ray_query : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform accelerationStructureEXT topLevelAS;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D outRadiance;

void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    vec3 origin = vec3(0.0, 0.0, 5.0);
    vec3 dir = normalize(vec3(vec2(pixel) * 0.001, -1.0));

    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsOpaqueEXT, 0xFF, origin, 0.001, dir, 100.0);
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            rayQueryConfirmIntersectionEXT(rq);
        }
    }

    float hit = (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) ? 1.0 : 0.0;
    imageStore(outRadiance, pixel, vec4(hit, hit, hit, 1.0));
}
)";
        auto res = ShaderCompiler::compileGLSL(rayQueryComp, Shader::Stage::Compute, "probe_rq.comp");
        INFO("ray_query error: " << res.errorMessage);
        REQUIRE(res.success);
        REQUIRE_FALSE(res.spirvCode.empty());
        REQUIRE(res.spirvCode[0] == 0x07230203u);
    }
}

TEST_CASE("Shader: Load GLSL, compileAndSave SPIR-V, hot-reload, and move semantics",
          "[render][vulkan][shader][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    SECTION("Load basic.vert and basic.frag directly from GLSL") {
        Shader vert;
        REQUIRE(vert.loadFromGLSL(fx.context, "src/shaders/basic.vert", Shader::Stage::Vertex));
        REQUIRE(vert.isInitialized());
        REQUIRE(vert.isGLSL());
        REQUIRE(vert.getModule() != vk::ShaderModule());
        REQUIRE(vert.getVkStage() == vk::ShaderStageFlagBits::eVertex);

        // Double load protection
        REQUIRE_FALSE(vert.loadFromGLSL(fx.context, "src/shaders/basic.frag", Shader::Stage::Fragment));

        Shader frag;
        REQUIRE(frag.loadFromGLSL(fx.context, "src/shaders/basic.frag", Shader::Stage::Fragment));
        REQUIRE(frag.isInitialized());
        REQUIRE(frag.isGLSL());
        REQUIRE(frag.getVkStage() == vk::ShaderStageFlagBits::eFragment);

        vert.cleanup(fx.context);
        frag.cleanup(fx.context);
        REQUIRE_FALSE(vert.isInitialized());
        REQUIRE(vert.getModule() == vk::ShaderModule());
    }

    SECTION("compileAndSave + loadFromSPIRV + nonexistent failure") {
        namespace fs = std::filesystem;
        fs::path tmpSpv = fs::temp_directory_path() / "usd_vk_test_basic_vert.spv";
        std::string vertGlsl = Shader::resolveShaderPath("src/shaders/basic.vert");

        REQUIRE(ShaderCompiler::compileAndSave(vertGlsl, tmpSpv.string(), Shader::Stage::Vertex));
        REQUIRE(fs::exists(tmpSpv));

        Shader shader;
        REQUIRE(shader.loadFromSPIRV(fx.context, tmpSpv.string(), Shader::Stage::Vertex));
        REQUIRE(shader.isInitialized());
        REQUIRE_FALSE(shader.isGLSL());
        REQUIRE(shader.getPath() == tmpSpv.string());
        REQUIRE(shader.getModule() != vk::ShaderModule());

        shader.cleanup(fx.context);
        REQUIRE_FALSE(shader.isInitialized());

        // Reload after cleanup
        REQUIRE(shader.loadFromSPIRV(fx.context, tmpSpv.string(), Shader::Stage::Vertex));
        REQUIRE(shader.isInitialized());
        shader.cleanup(fx.context);

        // Non-existent path fails
        REQUIRE_FALSE(shader.loadFromSPIRV(fx.context, "/nonexistent/usd_vk_missing.spv", Shader::Stage::Vertex));

        std::error_code ec;
        fs::remove(tmpSpv, ec);
    }

    SECTION("Live GLSL hot-reload replaces ShaderModule cleanly") {
        namespace fs = std::filesystem;
        fs::path tmpVert = fs::temp_directory_path() / "usd_vk_hotreload_test.vert";
        {
            std::ofstream out(tmpVert);
            out << "#version 450\nvoid main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }\n";
        }

        Shader shader;
        REQUIRE(shader.loadFromGLSL(fx.context, tmpVert.string(), Shader::Stage::Vertex));
        vk::ShaderModule initialModule = shader.getModule();
        REQUIRE(initialModule != vk::ShaderModule());

        // No change yet
        REQUIRE_FALSE(shader.checkForReload(fx.context));

        // Modify source and bump write time
        {
            std::ofstream out(tmpVert, std::ios::trunc);
            out << "#version 450\nvoid main() { gl_Position = vec4(0.5, 0.5, 0.0, 1.0); }\n";
        }
        auto prevTime = fs::last_write_time(tmpVert);
        fs::last_write_time(tmpVert, prevTime + std::chrono::seconds(2));

        REQUIRE(shader.checkForReload(fx.context));
        REQUIRE(shader.isInitialized());
        REQUIRE(shader.getModule() != vk::ShaderModule());

        shader.cleanup(fx.context);
        std::error_code ec;
        fs::remove(tmpVert, ec);
    }

    SECTION("Move construction and move assignment destroy prior module cleanly") {
        Shader s1;
        REQUIRE(s1.loadFromGLSL(fx.context, "src/shaders/basic.vert", Shader::Stage::Vertex));
        vk::ShaderModule mod1 = s1.getModule();

        Shader s2(std::move(s1));
        REQUIRE(s2.isInitialized());
        REQUIRE(s2.getModule() == mod1);
        REQUIRE_FALSE(s1.isInitialized());

        Shader s3;
        REQUIRE(s3.loadFromGLSL(fx.context, "src/shaders/basic.frag", Shader::Stage::Fragment));
        // Overwriting live s3 must destroy s3's old shader module without leaking
        s3 = std::move(s2);
        REQUIRE(s3.isInitialized());
        REQUIRE(s3.getModule() == mod1);
        REQUIRE_FALSE(s2.isInitialized());

        s3.cleanup(fx.context);
    }

    SECTION("Cleanup before load is safe") {
        Shader empty;
        REQUIRE_NOTHROW(empty.cleanup(fx.context));
        REQUIRE_FALSE(empty.isInitialized());
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

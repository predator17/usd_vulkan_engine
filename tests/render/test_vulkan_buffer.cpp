#include <catch2/catch_all.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_buffer.hpp>
#include "glfw_test_fixture.hpp"

#include <cstring>
#include <vector>

using usd_vk::IndexBuffer;
using usd_vk::UniformBuffer;
using usd_vk::VertexBuffer;
using usd_vk::VulkanBuffer;
using usd_vk::VulkanContext;

TEST_CASE("VulkanBuffer: Default construction", "[render][vulkan][buffer]") {
    VulkanBuffer buffer;

    REQUIRE_FALSE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == 0);
    REQUIRE(buffer.getBuffer() == vk::Buffer());
    REQUIRE(buffer.getMemory() == vk::DeviceMemory());
    REQUIRE(buffer.getAllocation() == VK_NULL_HANDLE);
}

TEST_CASE("VulkanBuffer: Create, double-create guard, cleanup and recreate",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanBuffer buffer;
    const vk::DeviceSize size = 1024;

    REQUIRE(buffer.create(fx.context, size,
                          vk::BufferUsageFlagBits::eVertexBuffer,
                          vk::MemoryPropertyFlagBits::eHostVisible |
                              vk::MemoryPropertyFlagBits::eHostCoherent));
    REQUIRE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == size);
    REQUIRE(buffer.getBuffer() != vk::Buffer());
    REQUIRE(buffer.getAllocation() != VK_NULL_HANDLE);

    // Double creation must fail
    REQUIRE_FALSE(buffer.create(fx.context, size,
                                vk::BufferUsageFlagBits::eVertexBuffer,
                                vk::MemoryPropertyFlagBits::eHostVisible));

    buffer.cleanup(fx.context);
    REQUIRE_FALSE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == 0);
    REQUIRE(buffer.getBuffer() == vk::Buffer());

    // Double cleanup is safe
    REQUIRE_NOTHROW(buffer.cleanup(fx.context));

    // Recreate with new size
    REQUIRE(buffer.create(fx.context, 512,
                          vk::BufferUsageFlagBits::eVertexBuffer,
                          vk::MemoryPropertyFlagBits::eDeviceLocal));
    REQUIRE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == 512);

    buffer.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanBuffer: Move semantics destroy prior allocation cleanly",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanBuffer bufA;
    VulkanBuffer bufB;

    REQUIRE(bufA.create(fx.context, 256,
                        vk::BufferUsageFlagBits::eVertexBuffer,
                        vk::MemoryPropertyFlagBits::eDeviceLocal));
    REQUIRE(bufB.create(fx.context, 512,
                        vk::BufferUsageFlagBits::eVertexBuffer,
                        vk::MemoryPropertyFlagBits::eDeviceLocal));

    vk::Buffer handleB = bufB.getBuffer();

    // Move-assign onto live bufA (must free bufA's old VMA allocation without leaking!)
    bufA = std::move(bufB);
    REQUIRE(bufA.isInitialized());
    REQUIRE(bufA.getSize() == 512);
    REQUIRE(bufA.getBuffer() == handleB);
    REQUIRE_FALSE(bufB.isInitialized());
    REQUIRE(bufB.getBuffer() == vk::Buffer());

    // Move-construct bufC from bufA
    VulkanBuffer bufC(std::move(bufA));
    REQUIRE(bufC.isInitialized());
    REQUIRE(bufC.getBuffer() == handleB);
    REQUIRE_FALSE(bufA.isInitialized());

    bufC.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VertexBuffer: Staging upload, GPU readback, and partial update",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    const std::vector<float> vertices = {
        -1.0f,  2.5f,  3.25f,
         4.5f, -5.0f,  6.75f,
         7.0f,  8.5f, -9.125f
    };
    const vk::DeviceSize byteSize = vertices.size() * sizeof(float);

    VertexBuffer buffer;
    REQUIRE(buffer.create(fx.context, vertices.data(), byteSize));
    REQUIRE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == byteSize);

    // Read back from DEVICE_LOCAL GPU memory and verify exact payload
    std::vector<float> readback(vertices.size(), 0.0f);
    REQUIRE(buffer.readback(fx.context, readback.data(), byteSize, 0));
    REQUIRE(readback == vertices);

    // Partial update at offset 3 floats
    const std::vector<float> patch = {42.0f, -43.5f, 44.25f};
    REQUIRE(buffer.update(fx.context, patch.data(), patch.size() * sizeof(float), 3 * sizeof(float)));

    std::vector<float> expected = vertices;
    expected[3] = patch[0];
    expected[4] = patch[1];
    expected[5] = patch[2];

    std::vector<float> updatedReadback(vertices.size(), 0.0f);
    REQUIRE(buffer.readback(fx.context, updatedReadback.data(), byteSize, 0));
    REQUIRE(updatedReadback == expected);

    buffer.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("IndexBuffer: Staging upload, GPU readback verification, and partial update",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    const std::vector<uint32_t> indices = {0, 1, 2, 2, 3, 0, 4, 5, 6, 7, 8, 9};
    const vk::DeviceSize byteSize = indices.size() * sizeof(uint32_t);

    IndexBuffer buffer;
    REQUIRE(buffer.create(fx.context, indices.data(), byteSize, static_cast<uint32_t>(indices.size())));
    REQUIRE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == byteSize);
    REQUIRE(buffer.getIndexCount() == indices.size());

    // GPU readback proves IndexBuffer::create(data) actually uploaded data to VRAM!
    std::vector<uint32_t> readback(indices.size(), 0xDEADBEEFu);
    REQUIRE(buffer.readback(fx.context, readback.data(), byteSize, 0));
    REQUIRE(readback == indices);

    // Update second triangle indices and verify GPU readback
    const std::vector<uint32_t> patch = {100u, 200u, 300u};
    REQUIRE(buffer.update(fx.context, patch.data(), patch.size() * sizeof(uint32_t), 3 * sizeof(uint32_t)));

    std::vector<uint32_t> expected = indices;
    expected[3] = 100u;
    expected[4] = 200u;
    expected[5] = 300u;

    std::vector<uint32_t> afterPatch(indices.size(), 0u);
    REQUIRE(buffer.readback(fx.context, afterPatch.data(), byteSize, 0));
    REQUIRE(afterPatch == expected);

    buffer.cleanup(fx.context);
    REQUIRE(buffer.getIndexCount() == 0);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("UniformBuffer: Persistent mapping, setData, and bounds checking",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    UniformBuffer buffer;
    REQUIRE(buffer.create(fx.context, 256));
    REQUIRE(buffer.isInitialized());
    REQUIRE(buffer.getSize() == 256);

    const float payload[4] = {1.25f, 2.5f, 3.75f, 4.0f};
    REQUIRE(buffer.setData(fx.context, payload, sizeof(payload)));

    // Verify mapped contents match written data
    void* mapped = buffer.map(fx.context);
    REQUIRE(mapped != nullptr);
    const auto* mappedFloats = static_cast<const float*>(mapped);
    REQUIRE(mappedFloats[0] == Catch::Approx(1.25f));
    REQUIRE(mappedFloats[1] == Catch::Approx(2.5f));
    REQUIRE(mappedFloats[2] == Catch::Approx(3.75f));
    REQUIRE(mappedFloats[3] == Catch::Approx(4.0f));
    buffer.unmap(fx.context);

    // Out-of-bounds write must be rejected
    std::vector<uint8_t> oversized(512, 0xAB);
    REQUIRE_FALSE(buffer.setData(fx.context, oversized.data(), oversized.size()));

    buffer.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanBuffer: Usages, large allocation, and buffer device address",
          "[render][vulkan][buffer][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    SECTION("Large 10 MB device-local allocation") {
        VulkanBuffer largeBuf;
        const vk::DeviceSize largeSize = 10 * 1024 * 1024;
        REQUIRE(largeBuf.create(fx.context, largeSize,
                                vk::BufferUsageFlagBits::eStorageBuffer |
                                    vk::BufferUsageFlagBits::eTransferDst,
                                vk::MemoryPropertyFlagBits::eDeviceLocal));
        REQUIRE(largeBuf.getSize() == largeSize);
        largeBuf.cleanup(fx.context);
    }

    SECTION("Shader device address when BDA is supported") {
        if (!fx.context.supportsBufferDeviceAddress()) {
            SKIP("GPU does not support VK_KHR_buffer_device_address");
        }
        VulkanBuffer bdaBuf;
        REQUIRE(bdaBuf.create(fx.context, 4096,
                              vk::BufferUsageFlagBits::eStorageBuffer |
                                  vk::BufferUsageFlagBits::eShaderDeviceAddress,
                              vk::MemoryPropertyFlagBits::eDeviceLocal));
        REQUIRE(bdaBuf.getDeviceAddress(fx.context) != 0);
        bdaBuf.cleanup(fx.context);
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>
#include <volk.h>

namespace xv::graphics::vulkan {
// Initializes the dynamic Vulkan loader (vulkan-1.dll / libvulkan.so.1) once per process.
bool ensure_loader();

struct ContextOptions {
    std::vector<const char *> instance_extensions;
    std::function<VkSurfaceKHR(VkInstance)> create_surface;
};

// Shared Vulkan 1.3 runtime context used by headless verification, compute/graphics pipelines,
// and presentation windows.
class Context {
  public:
    explicit Context(const ContextOptions &options = {});
    ~Context();
    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;

    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physical_device() const { return physical_device_; }
    VkDevice device() const { return device_; }
    VkSurfaceKHR surface() const { return surface_; }
    VkQueue queue() const { return queue_; }
    std::uint32_t queue_family() const { return queue_family_; }
    std::uint32_t api_version() const { return api_version_; }
    const std::string &adapter_name() const { return adapter_name_; }

    std::uint32_t find_memory_type(std::uint32_t allowed_bits, VkMemoryPropertyFlags required,
                                   VkMemoryPropertyFlags preferred = 0) const;

    void submit_immediate(const std::function<void(VkCommandBuffer)> &record) const;
    VkShaderModule create_shader_module(std::span<const std::uint8_t> spirv_bytes) const;
    VkShaderModule create_shader_module(std::span<const std::uint32_t> spirv_words) const;

    // Runs a SPIR-V compute shader bound to a single storage buffer (set 0, binding 0),
    // seeding `buffer_words` before dispatch and reading back the modified words.
    std::vector<std::uint32_t>
    dispatch_compute_storage(std::span<const std::uint32_t> spirv_words,
                             std::span<const std::uint32_t> initial_words,
                             std::uint32_t group_x = 1, std::uint32_t group_y = 1,
                             std::uint32_t group_z = 1, const char *entry = "main") const;

  private:
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool immediate_pool_ = VK_NULL_HANDLE;
    std::uint32_t queue_family_ = 0;
    std::uint32_t api_version_ = VK_API_VERSION_1_3;
    std::string adapter_name_;
};
} // namespace xv::graphics::vulkan

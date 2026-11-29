#include "backends/graphics/vulkan/context.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace xv::graphics::vulkan {
namespace {
void check_vk(VkResult result, const char *what) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(what) + " failed (VkResult " +
                                 std::to_string(static_cast<int>(result)) + ")");
}

int device_score(VkPhysicalDevice gpu) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(gpu, &props);
    switch (props.deviceType) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 400;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 300;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return 200;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return 100;
    default:
        return 50;
    }
}

bool has_device_extension(VkPhysicalDevice gpu, std::string_view wanted) {
    std::uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr) != VK_SUCCESS || !count)
        return false;
    std::vector<VkExtensionProperties> list(count);
    if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, list.data()) != VK_SUCCESS)
        return false;
    return std::any_of(list.begin(), list.end(), [&](const VkExtensionProperties &ext) {
        return wanted == ext.extensionName;
    });
}
} // namespace

bool ensure_loader() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = (volkInitialize() == VK_SUCCESS); });
    return ok;
}

Context::Context(const ContextOptions &options) {
    if (!ensure_loader())
        throw std::runtime_error(
            "Vulkan loader is unavailable; check that GPU drivers (vulkan-1.dll / libvulkan.so.1) "
            "are installed");

    std::uint32_t loader_version = volkGetInstanceVersion();
    if (loader_version == 0)
        loader_version = VK_API_VERSION_1_0;
    api_version_ = std::min<std::uint32_t>(loader_version, VK_API_VERSION_1_3);

    VkApplicationInfo app_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app_info.pApplicationName = "XValkyrie";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 0, 11);
    app_info.pEngineName = "XValkyrie";
    app_info.engineVersion = VK_MAKE_VERSION(0, 0, 11);
    app_info.apiVersion = api_version_;

    VkInstanceCreateInfo instance_ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance_ci.pApplicationInfo = &app_info;
    instance_ci.enabledExtensionCount =
        static_cast<std::uint32_t>(options.instance_extensions.size());
    instance_ci.ppEnabledExtensionNames =
        options.instance_extensions.empty() ? nullptr : options.instance_extensions.data();

    check_vk(vkCreateInstance(&instance_ci, nullptr, &instance_), "vkCreateInstance");
    volkLoadInstance(instance_);

    try {
        if (options.create_surface)
            surface_ = options.create_surface(instance_);

        std::uint32_t gpu_count = 0;
        check_vk(vkEnumeratePhysicalDevices(instance_, &gpu_count, nullptr),
                 "vkEnumeratePhysicalDevices");
        if (!gpu_count)
            throw std::runtime_error("No Vulkan physical devices reported by driver");
        std::vector<VkPhysicalDevice> gpus(gpu_count);
        check_vk(vkEnumeratePhysicalDevices(instance_, &gpu_count, gpus.data()),
                 "vkEnumeratePhysicalDevices");

        int best_score = -1;
        for (const auto candidate : gpus) {
            if (surface_ && !has_device_extension(candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
                continue;
            std::uint32_t family_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, nullptr);
            std::vector<VkQueueFamilyProperties> families(family_count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, families.data());
            for (std::uint32_t i = 0; i < family_count; ++i) {
                const auto flags = families[i].queueFlags;
                if (!families[i].queueCount || !(flags & VK_QUEUE_GRAPHICS_BIT) ||
                    !(flags & VK_QUEUE_COMPUTE_BIT))
                    continue;
                if (surface_) {
                    VkBool32 supported = VK_FALSE;
                    vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface_, &supported);
                    if (!supported)
                        continue;
                }
                const int score = device_score(candidate);
                if (score > best_score) {
                    best_score = score;
                    physical_device_ = candidate;
                    queue_family_ = i;
                }
                break;
            }
        }
        if (!physical_device_)
            throw std::runtime_error("No compatible Vulkan graphics/compute queue found");

        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physical_device_, &props);
        adapter_name_ = props.deviceName;
        api_version_ = std::min(api_version_, props.apiVersion);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_ci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_ci.queueFamilyIndex = queue_family_;
        queue_ci.queueCount = 1;
        queue_ci.pQueuePriorities = &priority;

        std::vector<const char *> device_extensions;
        if (surface_)
            device_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        VkDeviceCreateInfo device_ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        device_ci.queueCreateInfoCount = 1;
        device_ci.pQueueCreateInfos = &queue_ci;
        device_ci.enabledExtensionCount = static_cast<std::uint32_t>(device_extensions.size());
        device_ci.ppEnabledExtensionNames =
            device_extensions.empty() ? nullptr : device_extensions.data();

        check_vk(vkCreateDevice(physical_device_, &device_ci, nullptr, &device_), "vkCreateDevice");
        volkLoadDevice(device_);
        vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

        VkCommandPoolCreateInfo pool_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_ci.flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_ci.queueFamilyIndex = queue_family_;
        check_vk(vkCreateCommandPool(device_, &pool_ci, nullptr, &immediate_pool_),
                 "vkCreateCommandPool");
    } catch (...) {
        if (immediate_pool_)
            vkDestroyCommandPool(device_, immediate_pool_, nullptr);
        if (device_)
            vkDestroyDevice(device_, nullptr);
        if (surface_)
            vkDestroySurfaceKHR(instance_, surface_, nullptr);
        if (instance_)
            vkDestroyInstance(instance_, nullptr);
        throw;
    }
}

Context::~Context() {
    if (device_) {
        vkDeviceWaitIdle(device_);
        if (immediate_pool_)
            vkDestroyCommandPool(device_, immediate_pool_, nullptr);
        vkDestroyDevice(device_, nullptr);
    }
    if (surface_)
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_)
        vkDestroyInstance(instance_, nullptr);
}

std::uint32_t Context::find_memory_type(std::uint32_t allowed_bits, VkMemoryPropertyFlags required,
                                        VkMemoryPropertyFlags preferred) const {
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mem);
    for (const auto flags : {required | preferred, required}) {
        for (std::uint32_t i = 0; i < mem.memoryTypeCount; ++i)
            if ((allowed_bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
    }
    throw std::runtime_error("No compatible Vulkan memory type found");
}

void Context::submit_immediate(const std::function<void(VkCommandBuffer)> &record) const {
    VkCommandBufferAllocateInfo alloc_ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc_ci.commandPool = immediate_pool_;
    alloc_ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_ci.commandBufferCount = 1;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    check_vk(vkAllocateCommandBuffers(device_, &alloc_ci, &cmd), "vkAllocateCommandBuffers");

    VkCommandBufferBeginInfo begin_ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_ci.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check_vk(vkBeginCommandBuffer(cmd, &begin_ci), "vkBeginCommandBuffer");
    try {
        record(cmd);
    } catch (...) {
        vkFreeCommandBuffers(device_, immediate_pool_, 1, &cmd);
        throw;
    }
    check_vk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");

    VkFenceCreateInfo fence_ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    check_vk(vkCreateFence(device_, &fence_ci, nullptr, &fence), "vkCreateFence");

    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    const auto submit_res = vkQueueSubmit(queue_, 1, &submit, fence);
    if (submit_res == VK_SUCCESS)
        vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    vkDestroyFence(device_, fence, nullptr);
    vkFreeCommandBuffers(device_, immediate_pool_, 1, &cmd);
    check_vk(submit_res, "vkQueueSubmit");
}

VkShaderModule Context::create_shader_module(std::span<const std::uint8_t> spirv_bytes) const {
    if (spirv_bytes.empty() || (spirv_bytes.size() % 4) != 0)
        throw std::invalid_argument("SPIR-V bytecode size must be a non-zero multiple of 4 bytes");
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spirv_bytes.size();
    ci.pCode = reinterpret_cast<const std::uint32_t *>(spirv_bytes.data());
    VkShaderModule mod = VK_NULL_HANDLE;
    check_vk(vkCreateShaderModule(device_, &ci, nullptr, &mod), "vkCreateShaderModule");
    return mod;
}

VkShaderModule Context::create_shader_module(std::span<const std::uint32_t> spirv_words) const {
    return create_shader_module(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(spirv_words.data()), spirv_words.size() * 4));
}

std::vector<std::uint32_t> Context::dispatch_compute_storage(
    std::span<const std::uint32_t> spirv_words, std::span<const std::uint32_t> initial_words,
    std::uint32_t group_x, std::uint32_t group_y, std::uint32_t group_z, const char *entry) const {
    if (initial_words.empty())
        throw std::invalid_argument("dispatch_compute_storage requires at least one storage word");
    const VkDeviceSize byte_size = initial_words.size() * sizeof(std::uint32_t);

    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;

    auto cleanup = [&] {
        if (pipeline)
            vkDestroyPipeline(device_, pipeline, nullptr);
        if (pipe_layout)
            vkDestroyPipelineLayout(device_, pipe_layout, nullptr);
        if (desc_pool)
            vkDestroyDescriptorPool(device_, desc_pool, nullptr);
        if (set_layout)
            vkDestroyDescriptorSetLayout(device_, set_layout, nullptr);
        if (shader)
            vkDestroyShaderModule(device_, shader, nullptr);
        if (buffer)
            vkDestroyBuffer(device_, buffer, nullptr);
        if (memory)
            vkFreeMemory(device_, memory, nullptr);
    };

    try {
        VkBufferCreateInfo buf_ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buf_ci.size = byte_size;
        buf_ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check_vk(vkCreateBuffer(device_, &buf_ci, nullptr, &buffer), "vkCreateBuffer");

        VkMemoryRequirements reqs{};
        vkGetBufferMemoryRequirements(device_, buffer, &reqs);
        VkMemoryAllocateInfo alloc_ci{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc_ci.allocationSize = reqs.size;
        alloc_ci.memoryTypeIndex =
            find_memory_type(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check_vk(vkAllocateMemory(device_, &alloc_ci, nullptr, &memory), "vkAllocateMemory");
        check_vk(vkBindBufferMemory(device_, buffer, memory, 0), "vkBindBufferMemory");

        void *mapped = nullptr;
        check_vk(vkMapMemory(device_, memory, 0, byte_size, 0, &mapped), "vkMapMemory");
        std::memcpy(mapped, initial_words.data(), static_cast<std::size_t>(byte_size));
        vkUnmapMemory(device_, memory);

        shader = create_shader_module(spirv_words);

        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo sl_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl_ci.bindingCount = 1;
        sl_ci.pBindings = &binding;
        check_vk(vkCreateDescriptorSetLayout(device_, &sl_ci, nullptr, &set_layout),
                 "vkCreateDescriptorSetLayout");

        VkPipelineLayoutCreateInfo pl_ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl_ci.setLayoutCount = 1;
        pl_ci.pSetLayouts = &set_layout;
        check_vk(vkCreatePipelineLayout(device_, &pl_ci, nullptr, &pipe_layout),
                 "vkCreatePipelineLayout");

        VkComputePipelineCreateInfo cp_ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cp_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cp_ci.stage.module = shader;
        cp_ci.stage.pName = entry;
        cp_ci.layout = pipe_layout;
        check_vk(vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &cp_ci, nullptr, &pipeline),
                 "vkCreateComputePipelines");

        VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo dp_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp_ci.maxSets = 1;
        dp_ci.poolSizeCount = 1;
        dp_ci.pPoolSizes = &pool_size;
        check_vk(vkCreateDescriptorPool(device_, &dp_ci, nullptr, &desc_pool),
                 "vkCreateDescriptorPool");

        VkDescriptorSetAllocateInfo ds_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ds_alloc.descriptorPool = desc_pool;
        ds_alloc.descriptorSetCount = 1;
        ds_alloc.pSetLayouts = &set_layout;
        VkDescriptorSet desc_set = VK_NULL_HANDLE;
        check_vk(vkAllocateDescriptorSets(device_, &ds_alloc, &desc_set),
                 "vkAllocateDescriptorSets");

        VkDescriptorBufferInfo buf_info{buffer, 0, byte_size};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = desc_set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &buf_info;
        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);

        submit_immediate([&](VkCommandBuffer cmd) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1,
                                    &desc_set, 0, nullptr);
            vkCmdDispatch(cmd, group_x, group_y, group_z);

            VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = byte_size;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &barrier, 0,
                                 nullptr);
        });

        std::vector<std::uint32_t> out(initial_words.size());
        check_vk(vkMapMemory(device_, memory, 0, byte_size, 0, &mapped), "vkMapMemory readback");
        std::memcpy(out.data(), mapped, static_cast<std::size_t>(byte_size));
        vkUnmapMemory(device_, memory);

        cleanup();
        return out;
    } catch (...) {
        cleanup();
        throw;
    }
}
} // namespace xv::graphics::vulkan

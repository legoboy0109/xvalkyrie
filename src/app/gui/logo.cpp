#include "app/gui/logo.hpp"
#include "backends/graphics/vulkan/context.hpp"
#include <imgui_impl_vulkan.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stb_image.h>
#include <vector>

namespace xv {
Logos::~Logos() { release_all(); }

void Logos::destroy_entry(GpuTexture &entry) {
    if (!context_)
        return;
    VkDevice dev = context_->device();
    if (entry.info.texture) {
        ImGui_ImplVulkan_RemoveTexture(
            reinterpret_cast<VkDescriptorSet>(static_cast<std::uintptr_t>(entry.info.texture)));
        entry.info.texture = 0;
    }
    if (entry.view) {
        vkDestroyImageView(dev, static_cast<VkImageView>(entry.view), nullptr);
        entry.view = nullptr;
    }
    if (entry.image) {
        vkDestroyImage(dev, static_cast<VkImage>(entry.image), nullptr);
        entry.image = nullptr;
    }
    if (entry.memory) {
        vkFreeMemory(dev, static_cast<VkDeviceMemory>(entry.memory), nullptr);
        entry.memory = nullptr;
    }
}

void Logos::release_all() {
    for (auto &[path, decoding] : pending_)
        decoding.wait();
    pending_.clear();
    if (context_ && (!cache_.empty() || sampler_))
        vkDeviceWaitIdle(context_->device());
    for (auto &[path, entry] : cache_)
        destroy_entry(entry);
    cache_.clear();
    if (context_ && sampler_) {
        vkDestroySampler(context_->device(), static_cast<VkSampler>(sampler_), nullptr);
        sampler_ = nullptr;
    }
}

void Logos::forget(const std::filesystem::path &path) {
    const auto it = cache_.find(path);
    if (it == cache_.end())
        return;
    if (context_)
        vkDeviceWaitIdle(context_->device());
    destroy_entry(it->second);
    cache_.erase(it);
}

const LogoImage &Logos::get(const std::filesystem::path &path) {
    static const LogoImage none;
    if (const auto it = cache_.find(path); it != cache_.end())
        return it->second.info;
    if (const auto it = pending_.find(path); it != pending_.end()) {
        if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return none;
        const auto pixels = it->second.get();
        pending_.erase(it);

        GpuTexture entry;
        if (!pixels.rgba.empty() && context_) {
            VkDevice dev = context_->device();
            if (!sampler_) {
                VkSamplerCreateInfo samp_ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                samp_ci.magFilter = VK_FILTER_LINEAR;
                samp_ci.minFilter = VK_FILTER_LINEAR;
                samp_ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                samp_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                samp_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                samp_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                VkSampler s = VK_NULL_HANDLE;
                if (vkCreateSampler(dev, &samp_ci, nullptr, &s) == VK_SUCCESS)
                    sampler_ = s;
            }

            const VkDeviceSize upload_size = pixels.rgba.size();
            VkBuffer staging_buf = VK_NULL_HANDLE;
            VkDeviceMemory staging_mem = VK_NULL_HANDLE;
            VkImage img = VK_NULL_HANDLE;
            VkDeviceMemory img_mem = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;

            auto free_staging = [&] {
                if (staging_buf)
                    vkDestroyBuffer(dev, staging_buf, nullptr);
                if (staging_mem)
                    vkFreeMemory(dev, staging_mem, nullptr);
            };

            try {
                VkBufferCreateInfo buf_ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                buf_ci.size = upload_size;
                buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                if (vkCreateBuffer(dev, &buf_ci, nullptr, &staging_buf) == VK_SUCCESS) {
                    VkMemoryRequirements buf_reqs{};
                    vkGetBufferMemoryRequirements(dev, staging_buf, &buf_reqs);
                    VkMemoryAllocateInfo alloc_ci{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                    alloc_ci.allocationSize = buf_reqs.size;
                    alloc_ci.memoryTypeIndex = context_->find_memory_type(
                        buf_reqs.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    if (vkAllocateMemory(dev, &alloc_ci, nullptr, &staging_mem) == VK_SUCCESS &&
                        vkBindBufferMemory(dev, staging_buf, staging_mem, 0) == VK_SUCCESS) {
                        void *mapped = nullptr;
                        if (vkMapMemory(dev, staging_mem, 0, upload_size, 0, &mapped) ==
                            VK_SUCCESS) {
                            std::memcpy(mapped, pixels.rgba.data(), pixels.rgba.size());
                            vkUnmapMemory(dev, staging_mem);
                        }
                    }
                }

                VkImageCreateInfo img_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                img_ci.imageType = VK_IMAGE_TYPE_2D;
                img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
                img_ci.extent = {static_cast<std::uint32_t>(pixels.width),
                                 static_cast<std::uint32_t>(pixels.height), 1};
                img_ci.mipLevels = 1;
                img_ci.arrayLayers = 1;
                img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
                img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                img_ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                if (sampler_ && staging_mem &&
                    vkCreateImage(dev, &img_ci, nullptr, &img) == VK_SUCCESS) {
                    VkMemoryRequirements img_reqs{};
                    vkGetImageMemoryRequirements(dev, img, &img_reqs);
                    VkMemoryAllocateInfo img_alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                    img_alloc.allocationSize = img_reqs.size;
                    img_alloc.memoryTypeIndex = context_->find_memory_type(
                        img_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    if (vkAllocateMemory(dev, &img_alloc, nullptr, &img_mem) == VK_SUCCESS &&
                        vkBindImageMemory(dev, img, img_mem, 0) == VK_SUCCESS) {
                        VkImageViewCreateInfo view_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                        view_ci.image = img;
                        view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                        view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
                        view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        if (vkCreateImageView(dev, &view_ci, nullptr, &view) == VK_SUCCESS) {
                            context_->submit_immediate([&](VkCommandBuffer cmd) {
                                VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                                to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                                to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                                to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                                to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                to_dst.image = img;
                                to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                                     0, nullptr, 1, &to_dst);

                                VkBufferImageCopy region{};
                                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                region.imageExtent = {static_cast<std::uint32_t>(pixels.width),
                                                      static_cast<std::uint32_t>(pixels.height), 1};
                                vkCmdCopyBufferToImage(cmd, staging_buf, img,
                                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                                       &region);

                                VkImageMemoryBarrier to_read{
                                    VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                                to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                                to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                                to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                                to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                                to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                to_read.image = img;
                                to_read.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                                     nullptr, 0, nullptr, 1, &to_read);
                            });

                            VkDescriptorSet ds = ImGui_ImplVulkan_AddTexture(
                                static_cast<VkSampler>(sampler_), view,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            entry.info.texture =
                                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ds));
                            entry.info.width = pixels.width;
                            entry.info.height = pixels.height;
                            entry.image = img;
                            entry.memory = img_mem;
                            entry.view = view;
                        }
                    }
                }
                if (!entry.info.texture) {
                    if (view)
                        vkDestroyImageView(dev, view, nullptr);
                    if (img)
                        vkDestroyImage(dev, img, nullptr);
                    if (img_mem)
                        vkFreeMemory(dev, img_mem, nullptr);
                }
            } catch (...) {
                if (view)
                    vkDestroyImageView(dev, view, nullptr);
                if (img)
                    vkDestroyImage(dev, img, nullptr);
                if (img_mem)
                    vkFreeMemory(dev, img_mem, nullptr);
            }
            free_staging();
        }
        return cache_.emplace(path, std::move(entry)).first->second.info;
    }

    if (pending_.size() >= 4)
        return none;
    pending_.emplace(
        path, std::async(std::launch::async, [path] {
            Pixels result;
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            if (error || size == 0 || size > 8 * 1024 * 1024)
                return result;
            std::ifstream file(path, std::ios::binary);
            const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(file), {}};
            int width = 0, height = 0, channels = 0;
            if (!stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width,
                                       &height, &channels) ||
                width <= 0 || height <= 0 || width > 2048 || height > 2048)
                return result;
            auto *pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()),
                                                 &width, &height, &channels, 4);
            if (!pixels)
                return result;
            result.rgba.assign(pixels, pixels + static_cast<std::size_t>(width) *
                                                    static_cast<std::size_t>(height) * 4);
            result.width = width;
            result.height = height;
            stbi_image_free(pixels);
            return result;
        }));
    return none;
}
} // namespace xv

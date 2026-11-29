#include "backends/graphics/vulkan/offscreen.hpp"
#include "backends/graphics/vulkan/context.hpp"
#include <cstring>
#include <limits>
#include <stdexcept>

namespace xv::graphics::vulkan {
namespace {
void check_vk(VkResult res, const char *what) {
    if (res != VK_SUCCESS)
        throw std::runtime_error(std::string(what) + " failed");
}
} // namespace

Readback render(const ClearPass &pass) {
    const auto count = pass.validated_pixel_count();
    const auto width = pass.width, height = pass.height;

    Context ctx;
    VkDevice dev = ctx.device();

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkBuffer readback_buf = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem = VK_NULL_HANDLE;

    auto cleanup = [&] {
        if (framebuffer)
            vkDestroyFramebuffer(dev, framebuffer, nullptr);
        if (render_pass)
            vkDestroyRenderPass(dev, render_pass, nullptr);
        if (view)
            vkDestroyImageView(dev, view, nullptr);
        if (image)
            vkDestroyImage(dev, image, nullptr);
        if (image_mem)
            vkFreeMemory(dev, image_mem, nullptr);
        if (readback_buf)
            vkDestroyBuffer(dev, readback_buf, nullptr);
        if (readback_mem)
            vkFreeMemory(dev, readback_mem, nullptr);
    };

    try {
        VkImageCreateInfo img_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        img_ci.extent = {width, height, 1};
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check_vk(vkCreateImage(dev, &img_ci, nullptr, &image), "vkCreateImage");

        VkMemoryRequirements img_reqs{};
        vkGetImageMemoryRequirements(dev, image, &img_reqs);
        VkMemoryAllocateInfo img_alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        img_alloc.allocationSize = img_reqs.size;
        img_alloc.memoryTypeIndex =
            ctx.find_memory_type(img_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check_vk(vkAllocateMemory(dev, &img_alloc, nullptr, &image_mem), "vkAllocateMemory image");
        check_vk(vkBindImageMemory(dev, image, image_mem, 0), "vkBindImageMemory");

        VkImageViewCreateInfo view_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view_ci.image = image;
        view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check_vk(vkCreateImageView(dev, &view_ci, nullptr, &view), "vkCreateImageView");

        VkAttachmentDescription attachment{};
        attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
        attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &color_ref;

        VkRenderPassCreateInfo rp_ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp_ci.attachmentCount = 1;
        rp_ci.pAttachments = &attachment;
        rp_ci.subpassCount = 1;
        rp_ci.pSubpasses = &subpass;
        check_vk(vkCreateRenderPass(dev, &rp_ci, nullptr, &render_pass), "vkCreateRenderPass");

        VkFramebufferCreateInfo fb_ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb_ci.renderPass = render_pass;
        fb_ci.attachmentCount = 1;
        fb_ci.pAttachments = &view;
        fb_ci.width = width;
        fb_ci.height = height;
        fb_ci.layers = 1;
        check_vk(vkCreateFramebuffer(dev, &fb_ci, nullptr, &framebuffer), "vkCreateFramebuffer");

        const VkDeviceSize byte_count = count * sizeof(Rgba8);
        VkBufferCreateInfo buf_ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buf_ci.size = byte_count;
        buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check_vk(vkCreateBuffer(dev, &buf_ci, nullptr, &readback_buf), "vkCreateBuffer");

        VkMemoryRequirements buf_reqs{};
        vkGetBufferMemoryRequirements(dev, readback_buf, &buf_reqs);
        VkMemoryAllocateInfo buf_alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        buf_alloc.allocationSize = buf_reqs.size;
        buf_alloc.memoryTypeIndex = ctx.find_memory_type(buf_reqs.memoryTypeBits,
                                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        check_vk(vkAllocateMemory(dev, &buf_alloc, nullptr, &readback_mem),
                 "vkAllocateMemory buffer");
        check_vk(vkBindBufferMemory(dev, readback_buf, readback_mem, 0), "vkBindBufferMemory");

        ctx.submit_immediate([&](VkCommandBuffer cmd) {
            auto make_clear = [](Rgba8 rgba) {
                VkClearValue c{};
                for (std::size_t i = 0; i < 4; ++i)
                    c.color.float32[i] = static_cast<float>(rgba[i]) / 255.0f;
                return c;
            };
            const VkClearValue bg = make_clear(pass.background);

            VkRenderPassBeginInfo rp_begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rp_begin.renderPass = render_pass;
            rp_begin.framebuffer = framebuffer;
            rp_begin.renderArea = {{0, 0}, {width, height}};
            rp_begin.clearValueCount = 1;
            rp_begin.pClearValues = &bg;
            vkCmdBeginRenderPass(cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);
            for (const auto &rect : pass.rectangles) {
                VkClearAttachment ca{};
                ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca.colorAttachment = 0;
                ca.clearValue = make_clear(rect.color);
                VkClearRect cr{};
                cr.rect = {{static_cast<std::int32_t>(rect.x), static_cast<std::int32_t>(rect.y)},
                           {rect.width, rect.height}};
                cr.baseArrayLayer = 0;
                cr.layerCount = 1;
                vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
            }
            vkCmdEndRenderPass(cmd);

            VkImageMemoryBarrier to_transfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            to_transfer.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            to_transfer.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_transfer.image = image;
            to_transfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &to_transfer);

            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_buf,
                                   1, &region);

            VkBufferMemoryBarrier to_host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_host.buffer = readback_buf;
            to_host.size = byte_count;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                                 0, nullptr, 1, &to_host, 0, nullptr);
        });

        Readback out{ctx.adapter_name(), std::vector<Rgba8>(count)};
        void *mapped = nullptr;
        check_vk(vkMapMemory(dev, readback_mem, 0, byte_count, 0, &mapped), "vkMapMemory");
        std::memcpy(out.pixels.data(), mapped, static_cast<std::size_t>(byte_count));
        vkUnmapMemory(dev, readback_mem);
        cleanup();
        return out;
    } catch (...) {
        cleanup();
        throw;
    }
}

Readback self_check() {
    const Rgba8 background{13, 47, 73, 255}, first{191, 23, 87, 128}, last{37, 211, 83, 0};
    const ClearPass pass{37, 23, background, {{0, 3, 21, 20, first}, {10, 0, 27, 11, last}}};
    auto result = render(pass);
    for (std::uint32_t y = 0; y < pass.height; ++y) {
        for (std::uint32_t x = 0; x < pass.width; ++x) {
            const auto expected = y < 11 && x >= 10 ? last : y >= 3 && x < 21 ? first : background;
            if (result.pixels.at(y * pass.width + x) != expected)
                throw std::runtime_error("RGBA8 readback mismatch at (" + std::to_string(x) + ", " +
                                         std::to_string(y) + ")");
        }
    }
    return result;
}
} // namespace xv::graphics::vulkan

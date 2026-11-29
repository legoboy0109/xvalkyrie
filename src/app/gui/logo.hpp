#pragma once
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <vector>

namespace xv::graphics::vulkan {
class Context;
}

namespace xv {
struct LogoImage {
    std::uint64_t texture = 0;
    int width = 0, height = 0;
};

// Pictures of the library as Vulkan sampled textures, decoded off the window thread.
class Logos {
  public:
    explicit Logos(graphics::vulkan::Context *context = nullptr) : context_(context) {}
    ~Logos();
    Logos(const Logos &) = delete;
    Logos &operator=(const Logos &) = delete;

    void attach(graphics::vulkan::Context *context) { context_ = context; }
    void release_all();

    const LogoImage &get(const std::filesystem::path &path);
    void forget(const std::filesystem::path &path);
    bool loading() const { return !pending_.empty(); }

  private:
    struct Pixels {
        std::vector<unsigned char> rgba;
        int width = 0, height = 0;
    };
    struct GpuTexture {
        LogoImage info;
        void *image = nullptr;
        void *memory = nullptr;
        void *view = nullptr;
    };
    void destroy_entry(GpuTexture &entry);

    graphics::vulkan::Context *context_ = nullptr;
    void *sampler_ = nullptr;
    std::map<std::filesystem::path, GpuTexture> cache_;
    std::map<std::filesystem::path, std::future<Pixels>> pending_;
};
} // namespace xv

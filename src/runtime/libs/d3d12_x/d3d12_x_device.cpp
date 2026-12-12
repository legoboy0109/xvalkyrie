#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
std::mutex uploader_mutex;
void upload_placements_d3d12(ID3D12CommandQueue *queue) {
    // shader resource states are a direct queue's: the uploads wait for one
    if (!is_direct_queue(queue))
        return;
    const std::lock_guard lock(uploader_mutex);
    auto uploads = take_d3d12_uploads();
    if (uploads.empty())
        return;
    // XV_D3D_NO_UPLOADS: what the title wrote into its textures is dropped, to tell whether
    // the host loses the device over it
    if (std::getenv("XV_D3D_NO_UPLOADS")) {
        for (auto &upload : uploads)
            upload.resource->Release();
        return;
    }
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_TRACE") && shown++ < 5) {
        std::fprintf(stderr,
                     "[Runtime] uploading %zu placement textures, the first with %zu "
                     "subresources\n",
                     uploads.size(), uploads[0].subresources.size());
        std::fflush(stderr);
    }
    static Uploader uploader;
    ID3D12Device *device = nullptr;
    queue->GetDevice(IID_PPV_ARGS(&device));
    const auto give_up = [&] {
        for (auto &upload : uploads)
            upload.resource->Release();
        device->Release();
    };
    if (!uploader.fence &&
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&uploader.fence))))
        return give_up();
    auto &turn = uploader.turns[uploader.next++ % uploader.turns.size()];
    if (!turn.list &&
        (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&turn.allocator))) ||
         FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, turn.allocator,
                                          nullptr, IID_PPV_ARGS(&turn.list)))))
        return give_up();
    if (turn.value) {
        if (uploader.fence->GetCompletedValue() < turn.value) {
            auto *const event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            uploader.fence->SetEventOnCompletion(turn.value, event);
            const auto waited = WaitForSingleObject(event, 5000);
            CloseHandle(event);
            if (waited != WAIT_OBJECT_0) {
                std::fprintf(stderr,
                             "[Runtime] the uploads before these are not done after 5 s (the "
                             "queue is at %llu of %llu, device 0x%08lx)%c",
                             static_cast<unsigned long long>(uploader.fence->GetCompletedValue()),
                             static_cast<unsigned long long>(turn.value),
                             static_cast<unsigned long>(device->GetDeviceRemovedReason()), 10);
                std::fflush(stderr);
            }
        }
        for (auto *texture : turn.textures)
            texture->Release();
        turn.textures.clear();
        turn.allocator->Reset();
        turn.list->Reset(turn.allocator, nullptr);
    }
    // the staging buffer is grown to hold every texture's texels
    const auto convertible = [](const PlacementUpload &upload, const D3D12_RESOURCE_DESC &desc) {
        return upload.format == desc.Format || convert_row(upload.format, nullptr, nullptr, 0);
    };
    const auto aligned = [](UINT64 bytes) {
        return (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
               ~UINT64{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1};
    };
    UINT64 total = 0;
    for (auto &upload : uploads) {
        const auto desc = upload.resource->GetDesc();
        UINT64 bytes = 0;
        // as many of the host's subresources as it has, fewer than the title's for a texture
        // without its first levels
        const UINT host_count =
            std::max<UINT>(desc.MipLevels, 1) *
            (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize);
        if (convertible(upload, desc))
            device->GetCopyableFootprints(
                &desc, 0, std::min(static_cast<UINT>(upload.subresources.size()), host_count), 0,
                nullptr, nullptr, nullptr, &bytes);
        total += aligned(bytes);
    }
    if (total > turn.size) {
        if (turn.staging)
            turn.staging->Release();
        turn.staging = nullptr;
        turn.size = std::bit_ceil(std::max<UINT64>(total, 16 << 20));
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC buffer_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                              0,
                                              turn.size,
                                              1,
                                              1,
                                              1,
                                              DXGI_FORMAT_UNKNOWN,
                                              {1, 0},
                                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                              D3D12_RESOURCE_FLAG_NONE};
        void *mapped = nullptr;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&turn.staging))) ||
            FAILED(turn.staging->Map(0, nullptr, &mapped))) {
            if (turn.staging)
                turn.staging->Release();
            turn.staging = nullptr;
            turn.size = 0;
            // closed, and reset when its turn comes again
            turn.list->Close();
            queue->Signal(uploader.fence, ++uploader.value);
            turn.value = uploader.value;
            return give_up();
        }
        turn.mapped = static_cast<std::uint8_t *>(mapped);
    }
    std::string what; // of each texture, should the host turn the list down
    UINT64 offset = 0;
    for (auto &upload : uploads) {
        const auto desc = upload.resource->GetDesc();
        // texels in a format of the console's own whose stand-in has another layout are
        // converted; where there is no way to, the host's texture keeps what it has
        if (!convertible(upload, desc)) {
            upload.resource->Release();
            continue;
        }
        // the title's subresource each of the host's is, the same but for a texture that has
        // not its first levels (texture_lod)
        std::vector<UINT> title_of;
        if (const auto dropped = dropped_of(upload.resource); dropped.levels) {
            const UINT host_mips = dropped.title_mips - dropped.levels;
            for (UINT title = 0; title < upload.subresources.size(); ++title)
                if (title % dropped.title_mips >= dropped.levels)
                    title_of.push_back(title);
            if (title_of.size() % host_mips)
                title_of.clear();
        } else {
            for (UINT title = 0; title < upload.subresources.size(); ++title)
                title_of.push_back(title);
        }
        const auto count = static_cast<UINT>(title_of.size());
        if (!count) {
            upload.resource->Release();
            continue;
        }
        back_texture(queue, device, upload.resource);
        what += " [dimension " + std::to_string(desc.Dimension) + " " + std::to_string(desc.Width) +
                "x" + std::to_string(desc.Height) + "x" + std::to_string(desc.DepthOrArraySize) +
                " mips " + std::to_string(desc.MipLevels) + " format " +
                std::to_string(desc.Format) + " samples " + std::to_string(desc.SampleDesc.Count) +
                " flags " + std::to_string(desc.Flags) + ", " + std::to_string(count) +
                " subresources]";
        if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 40) {
            UINT64 total = 0;
            device->GetCopyableFootprints(&desc, 0, count, 0, nullptr, nullptr, nullptr, &total);
            std::fprintf(stderr, "[Lost] an upload of%s: %llu bytes%c",
                         what.substr(what.rfind('[') - 1).c_str(),
                         static_cast<unsigned long long>(total), 10);
            std::fflush(stderr);
        }
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
        std::vector<UINT> rows(count);
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&desc, 0, count, offset, footprints.data(), rows.data(),
                                      nullptr, &bytes);
        offset += aligned(bytes);
        auto *const buffer = turn.staging;
        auto *const mapped = turn.mapped;
        {
            for (UINT i = 0; i < count; ++i) {
                const auto &source = upload.subresources[title_of[i]];
                const auto pitch = upload.pitches[title_of[i]];
                // each slice of a volume after the one before it, in both
                const auto plane = std::size_t{pitch} * rows[i];
                for (UINT slice = 0; slice < footprints[i].Footprint.Depth; ++slice)
                    for (UINT line = 0;
                         line < rows[i] &&
                         slice * plane + std::size_t{line + 1} * pitch <= source.size();
                         ++line) {
                        auto *const to = mapped + footprints[i].Offset +
                                         (std::size_t{slice} * rows[i] + line) *
                                             footprints[i].Footprint.RowPitch;
                        const auto *const from = reinterpret_cast<const std::uint8_t *>(
                            source.data() + slice * plane + std::size_t{line} * pitch);
                        if (upload.format != desc.Format)
                            convert_row(upload.format, from, to, footprints[i].Footprint.Width);
                        else
                            std::memcpy(to, from, pitch);
                    }
            }
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {upload.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COPY_DEST};
            turn.list->ResourceBarrier(1, &barrier);
            for (UINT i = 0; i < count; ++i) {
                const D3D12_TEXTURE_COPY_LOCATION target{upload.resource,
                                                         D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                                                         {.SubresourceIndex = i}};
                const D3D12_TEXTURE_COPY_LOCATION source{buffer,
                                                         D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                                         {.PlacedFootprint = footprints[i]}};
                turn.list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
            }
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            turn.list->ResourceBarrier(1, &barrier);
            // the title may let go of the texture before the GPU copies into it
            turn.textures.push_back(upload.resource);
        }
    }
    // a list the host turned down is not executed: the host drops the device for that
    if (const auto closed = turn.list->Close(); FAILED(closed)) {
        std::fprintf(stderr,
                     "[Runtime] the upload of %zu textures the title wrote is turned down "
                     "(0x%08lx) and what it wrote is lost:%s%c",
                     uploads.size(), static_cast<unsigned long>(closed), what.c_str(), 10);
        report_messages();
    } else {
        const bool had = SUCCEEDED(device->GetDeviceRemovedReason());
        ID3D12CommandList *const lists[] = {turn.list};
        queue->ExecuteCommandLists(1, lists);
        if (const auto reason = device->GetDeviceRemovedReason(); had && FAILED(reason)) {
            std::fprintf(stderr,
                         "[Runtime] the host drops the device (0x%08lx) at the upload of %zu "
                         "textures the title wrote:%s%c",
                         static_cast<unsigned long>(reason), uploads.size(), what.c_str(), 10);
            std::fflush(stderr);
        }
    }
    queue->Signal(uploader.fence, ++uploader.value);
    turn.value = uploader.value;
    device->Release();
}
std::mutex order_mutex;
std::map<ID3D12CommandQueue *, QueueOrder> queue_orders;
UINT64 free_until(QueueOrder &order) {
    while (!order.waits.empty() &&
           order.waits.front().fence->GetCompletedValue() >= order.waits.front().value) {
        order.waits.front().fence->Release();
        order.waits.pop_front();
    }
    return order.waits.empty() ? order.submitted : order.waits.front().after;
}
void note_wait(QueueOrder &order, ID3D12Fence *fence, UINT64 value) {
    if (fence->GetCompletedValue() >= value)
        return;
    fence->AddRef();
    order.waits.push_back({order.submitted, fence, value});
}
void note_queue_wait(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value) {
    if (!fence)
        return;
    const std::lock_guard lock(order_mutex);
    note_wait(queue_orders[queue], fence, value);
}
std::set<ID3D12CommandQueue *> copy_queues;
void remember_copy_queue(ID3D12CommandQueue *queue) {
    const std::lock_guard lock(order_mutex);
    copy_queues.insert(queue);
}
bool is_direct_queue(ID3D12CommandQueue *queue) {
    if (!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;
    const std::lock_guard lock(order_mutex);
    return !copy_queues.contains(queue);
}
void forget_queue(ID3D12CommandQueue *queue) {
    const std::lock_guard lock(order_mutex);
    copy_queues.erase(queue);
    const auto found = queue_orders.find(queue);
    if (found == queue_orders.end())
        return;
    for (const auto &pending : found->second.waits)
        pending.fence->Release();
    if (found->second.fence)
        found->second.fence->Release();
    queue_orders.erase(found);
}
extern std::mutex fence_mutex;
extern std::map<ID3D12Fence *, FollowedFence> followed_fences;
struct MemorySyncState {
    std::mutex mutex;
    ID3D12Device *device = nullptr;
    ID3D12Fence *fence = nullptr;
    UINT64 next_value = 0;
    std::map<std::uint64_t, std::pair<ID3D12CommandQueue *, UINT64>> last_write;
};
MemorySyncState memory_sync;

void wait_followed_and_memory_fences(ID3D12CommandQueue *queue,
                                     std::span<const ListProxy::MemoryWait> waits) {
    if (waits.empty())
        return;
    std::vector<std::pair<ID3D12Fence *, UINT64>> fence_waits;
    {
        const std::lock_guard lock(fence_mutex);
        for (const auto &w : waits) {
            for (const auto &[f, followed] : followed_fences) {
                const auto faddr = reinterpret_cast<std::uint64_t>(&followed.completed->value);
                if ((w.address & ~7ull) == (faddr & ~7ull)) {
                    f->AddRef();
                    fence_waits.emplace_back(f, w.value);
                    break;
                }
            }
        }
    }
    for (const auto &[f, val] : fence_waits) {
        if (val > 0 && f->GetCompletedValue() < val) {
            if (SUCCEEDED(queue->Wait(f, val)))
                note_queue_wait(queue, f, val);
        }
        f->Release();
    }
    ID3D12Fence *mem_fence = nullptr;
    UINT64 mem_val = 0;
    {
        const std::lock_guard lock(memory_sync.mutex);
        if (memory_sync.fence) {
            for (const auto &w : waits) {
                if (const auto found = memory_sync.last_write.find(w.address & ~7ull);
                    found != memory_sync.last_write.end() && found->second.first != queue)
                    mem_val = std::max(mem_val, found->second.second);
            }
            if (mem_val > 0 && memory_sync.fence->GetCompletedValue() < mem_val) {
                mem_fence = memory_sync.fence;
                mem_fence->AddRef();
            }
        }
    }
    if (mem_fence) {
        if (SUCCEEDED(queue->Wait(mem_fence, mem_val)))
            note_queue_wait(queue, mem_fence, mem_val);
        mem_fence->Release();
    }
}

void signal_memory_writes(ID3D12CommandQueue *queue, std::span<const std::uint64_t> writes) {
    if (writes.empty())
        return;
    const std::lock_guard lock(memory_sync.mutex);
    ID3D12Device *dev = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
        return;
    if (memory_sync.device != dev) {
        if (memory_sync.fence)
            memory_sync.fence->Release();
        memory_sync.fence = nullptr;
        memory_sync.next_value = 0;
        memory_sync.last_write.clear();
        memory_sync.device = dev;
    }
    if (!memory_sync.fence)
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&memory_sync.fence));
    dev->Release();
    if (!memory_sync.fence)
        return;
    const UINT64 val = ++memory_sync.next_value;
    if (SUCCEEDED(queue->Signal(memory_sync.fence, val))) {
        for (const auto addr : writes)
            memory_sync.last_write[addr & ~7ull] = {queue, val};
    }
}

void order_before(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists) {
    bool waits = false;
    std::vector<ListProxy::MemoryWait> mem_waits;
    {
        const std::lock_guard lock(proxy_mutex);
        for (UINT i = 0; i < count; ++i) {
            if (!list_proxies.contains(lists[i]))
                continue;
            const auto *const lp =
                static_cast<const ListProxy *>(static_cast<const void *>(lists[i]));
            if (lp->waits_memory) {
                waits = true;
                mem_waits.insert(mem_waits.end(), lp->memory_waits.begin(), lp->memory_waits.end());
            }
        }
    }
    if (!waits)
        return;
    wait_followed_and_memory_fences(queue, mem_waits);
    const std::lock_guard lock(order_mutex);
    auto &own = queue_orders[queue];
    for (auto &[other, order] : queue_orders) {
        if (other == queue || !order.fence)
            continue;
        if (const auto until = free_until(order);
            until && SUCCEEDED(queue->Wait(order.fence, until)))
            note_wait(own, order.fence, until);
    }
}
void order_after(ID3D12CommandQueue *queue) {
    const std::lock_guard lock(order_mutex);
    auto &order = queue_orders[queue];
    if (!order.fence) {
        ID3D12Device *device = nullptr;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
            return;
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&order.fence));
        device->Release();
        if (!order.fence)
            return;
    }
    if (SUCCEEDED(queue->Signal(order.fence, order.submitted + 1)))
        ++order.submitted;
}
void sync_aliased_textures(ID3D12CommandQueue *queue) {
    static const bool off = [] {
        const auto *const v = std::getenv("XV_ALIAS_SYNC");
        return v && std::string_view(v) == "0";
    }();
    if (off || !is_direct_queue(queue))
        return;
    std::vector<AliasedTexture> items;
    {
        const std::lock_guard lock(aliased_texture_mutex);
        if (aliased_textures.empty())
            return;
        items.reserve(aliased_textures.size());
        for (const auto &[k, v] : aliased_textures) {
            v.dest->AddRef();
            v.source->AddRef();
            v.through->AddRef();
            items.push_back(v);
        }
    }
    static std::mutex sync_mutex;
    const std::lock_guard lock(sync_mutex);
    static Uploader syncer;
    ID3D12Device *device = nullptr;
    queue->GetDevice(IID_PPV_ARGS(&device));
    const auto release_items = [&] {
        for (auto &it : items) {
            it.dest->Release();
            it.source->Release();
            it.through->Release();
        }
    };
    if (!device) {
        release_items();
        return;
    }
    if (!syncer.fence &&
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&syncer.fence)))) {
        release_items();
        device->Release();
        return;
    }
    auto &turn = syncer.turns[syncer.next++ % syncer.turns.size()];
    if (!turn.list &&
        (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&turn.allocator))) ||
         FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, turn.allocator,
                                          nullptr, IID_PPV_ARGS(&turn.list))))) {
        release_items();
        device->Release();
        return;
    }
    if (turn.value) {
        if (syncer.fence->GetCompletedValue() < turn.value) {
            auto *const event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            syncer.fence->SetEventOnCompletion(turn.value, event);
            WaitForSingleObject(event, 5000);
            CloseHandle(event);
        }
        for (auto *r : turn.textures)
            r->Release();
        turn.textures.clear();
        turn.allocator->Reset();
        turn.list->Reset(turn.allocator, nullptr);
    }
    for (auto &it : items) {
        const auto s_state = tracked_state(it.source, D3D12_RESOURCE_STATE_COMMON);
        const auto d_state = tracked_state(it.dest, D3D12_RESOURCE_STATE_COMMON);
        std::vector<D3D12_RESOURCE_BARRIER> pre;
        if (s_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {it.source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s_state,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
            pre.push_back(b);
        }
        if (d_state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {it.dest, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, d_state,
                            D3D12_RESOURCE_STATE_COPY_DEST};
            pre.push_back(b);
        }
        if (!pre.empty())
            turn.list->ResourceBarrier(static_cast<UINT>(pre.size()), pre.data());
        for (UINT i = 0; i < it.src_fp.size(); ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{
                it.through, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst_loc.PlacedFootprint = it.src_fp[i];
            D3D12_TEXTURE_COPY_LOCATION src_loc{
                it.source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            src_loc.SubresourceIndex = i;
            turn.list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }
        {
            D3D12_RESOURCE_BARRIER mid{};
            mid.Transition = {it.through, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            turn.list->ResourceBarrier(1, &mid);
        }
        for (UINT i = 0; i < it.dst_fp.size(); ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{
                it.dest, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            dst_loc.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION src_loc{
                it.through, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src_loc.PlacedFootprint = it.dst_fp[i];
            turn.list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }
        std::vector<D3D12_RESOURCE_BARRIER> post;
        if (s_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {it.source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_SOURCE, s_state};
            post.push_back(b);
        }
        if (d_state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {it.dest, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, d_state};
            post.push_back(b);
        }
        if (!post.empty())
            turn.list->ResourceBarrier(static_cast<UINT>(post.size()), post.data());
        turn.textures.push_back(it.dest);
        turn.textures.push_back(it.source);
        turn.textures.push_back(it.through);
    }
    if (SUCCEEDED(turn.list->Close())) {
        const bool had = SUCCEEDED(device->GetDeviceRemovedReason());
        ID3D12CommandList *const list = turn.list;
        queue->ExecuteCommandLists(1, &list);
        if (const auto reason = device->GetDeviceRemovedReason(); had && FAILED(reason)) {
            std::fprintf(
                stderr, "[Runtime] sync_aliased_textures dropped the device: 0x%08lx (%zu items)\n",
                static_cast<unsigned long>(reason), items.size());
            std::fflush(stderr);
        }
        turn.value = ++syncer.value;
        queue->Signal(syncer.fence, turn.value);
    } else {
        for (auto *r : turn.textures)
            r->Release();
        turn.textures.clear();
        turn.allocator->Reset();
        turn.list->Reset(turn.allocator, nullptr);
    }
    device->Release();
}
void STDMETHODCALLTYPE execute_command_lists(ID3D12CommandQueue *self, UINT count,
                                             ID3D12CommandList *const *lists) {
    if (const auto *text = std::getenv("XV_D3D_SLOW"))
        Sleep(std::atoi(text));
    decode_written_heaps();
    upload_scratch(self);
    copy_twins();
    upload_placements_d3d12(self);
    sync_aliased_textures(self);
    std::vector<ID3D12CommandList *> host(count);
    for (UINT i = 0; i < count; ++i)
        host[i] = host_list(lists[i]);
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 80) {
        std::fprintf(
            stderr, "[Lost] thread %lu queue %p (type %d) executes %u lists:", GetCurrentThreadId(),
            static_cast<void *>(self), static_cast<int>(self->GetDesc().Type), count);
        for (UINT i = 0; i < count; ++i)
            std::fprintf(stderr, " %p (type %d)", static_cast<void *>(lists[i]),
                         host[i] ? static_cast<int>(host[i]->GetType()) : -1);
        std::fprintf(stderr, "%c", 10);
        std::fflush(stderr);
    }
    order_before(self, count, lists);
    std::vector<std::uint64_t> all_writes;
    // the lists' work on memory, in their order (when_run)
    for (UINT i = 0; i < count; ++i) {
        ListProxy *lp = nullptr;
        {
            const std::lock_guard lock(proxy_mutex);
            if (list_proxies.contains(lists[i]))
                lp = static_cast<ListProxy *>(static_cast<void *>(lists[i]));
        }
        if (!lp)
            continue;
        all_writes.insert(all_writes.end(), lp->memory_writes.begin(), lp->memory_writes.end());
        for (const auto &work : lp->on_memory)
            work();
    }
    {
        const std::lock_guard lock(proxy_mutex);
        for (UINT i = 0; i < count; ++i)
            if (list_proxies.contains(lists[i]) &&
                static_cast<ListProxy *>(static_cast<void *>(lists[i]))->broken)
                host[i] = nullptr;
        std::erase(host, nullptr);
    }
    if (!host.empty())
        self->ExecuteCommandLists(static_cast<UINT>(host.size()), host.data());
    signal_memory_writes(self, all_writes);
    order_after(self);
    {
        ID3D12Fence *sub_fence = nullptr;
        UINT64 sub_val = 0;
        {
            const std::lock_guard lock(order_mutex);
            if (const auto it = queue_orders.find(self);
                it != queue_orders.end() && it->second.fence) {
                sub_fence = it->second.fence;
                sub_fence->AddRef();
                sub_val = it->second.submitted;
            }
        }
        if (sub_fence) {
            const std::lock_guard lock(proxy_mutex);
            for (UINT i = 0; i < count; ++i) {
                if (!list_proxies.contains(lists[i]))
                    continue;
                auto *const lp = static_cast<ListProxy *>(static_cast<void *>(lists[i]));
                if (lp->inflight_fence)
                    lp->inflight_fence->Release();
                lp->inflight_fence = sub_fence;
                sub_fence->AddRef();
                lp->inflight_value = sub_val;
            }
            sub_fence->Release();
        }
    }
    // the submission the host drops the device at
    if (static std::atomic<bool> told{false}; !told.load())
        if (auto *const device = d3d12_device.load();
            device && FAILED(device->GetDeviceRemovedReason()) && !told.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] the host drops the device at a submission of %u lists:", count);
            for (UINT i = 0; i < count; ++i)
                std::fprintf(stderr, " %p (type %d)", static_cast<void *>(lists[i]),
                             host[i] ? static_cast<int>(host[i]->GetType()) : -1);
            std::fprintf(stderr, "\n");
            report_failure();
        }
    // XV_D3D_SYNC: the GPU done with this work before the title goes on, to tell its waits
    // from ours
    if (std::getenv("XV_D3D_SYNC")) {
        static ID3D12Fence *fence = nullptr;
        static UINT64 value = 0;
        if (!fence) {
            ID3D12Device *device = nullptr;
            self->GetDevice(IID_PPV_ARGS(&device));
            device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
            device->Release();
        }
        self->Signal(fence, ++value);
        auto *const event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 5000);
        CloseHandle(event);
    }
}
HRESULT STDMETHODCALLTYPE set_allocator_callback_x(void *, void *, void *) { return S_OK; }
HRESULT STDMETHODCALLTYPE ignored_allocator_method(void *) { return S_OK; }
HRESULT STDMETHODCALLTYPE create_command_allocator(ID3D12Device *self, UINT type, REFIID iid,
                                                   void **allocator) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, REFIID, void **);
    const auto result =
        original<Create>(self, 9)(self, static_cast<UINT>(host_list_type(type)), iid, allocator);
    if (SUCCEEDED(result) && allocator && *allocator)
        console_command_allocator(*allocator);
    return result;
}
std::mutex fence_mutex;
std::map<ID3D12Fence *, FollowedFence> followed_fences;
HANDLE fence_moved = nullptr;
void copy_completed_value(ID3D12Fence *fence, FollowedFence &followed) {
    const auto completed = fence->GetCompletedValue();
    // UINT64_MAX: the device was removed, and the value stays. A title that waits on the
    // fence's memory sees it before it submits again, and may stop then: this tells of it
    // before the title has the value.
    if (static std::atomic<bool> told{false}; completed == UINT64_MAX && !told.exchange(true)) {
        std::fprintf(stderr, "[Runtime] a fence the title watches reads as the device removed\n");
        report_failure();
    }
    followed.completed->value.store(completed, std::memory_order_release);
    if (fence_moved && completed != UINT64_MAX && followed.armed != completed + 1 &&
        SUCCEEDED(fence->SetEventOnCompletion(completed + 1, fence_moved)))
        followed.armed = completed + 1;
}
void follow_fences() {
    for (;;) {
        WaitForSingleObject(fence_moved, INFINITE);
        std::vector<ID3D12Fence *> unused;
        {
            const std::lock_guard lock(fence_mutex);
            for (auto at = followed_fences.begin(); at != followed_fences.end();) {
                // ours is the only reference left: the title's last went through the host
                at->first->AddRef();
                if (at->first->Release() == 1) {
                    unused.push_back(at->first);
                    at = followed_fences.erase(at);
                    continue;
                }
                copy_completed_value(at->first, at->second);
                ++at;
            }
        }
        for (auto *const fence : unused)
            fence->Release();
    }
}
D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE fence_gpu_address(ID3D12Fence *self) {
    static std::once_flag started;
    std::call_once(started, [] {
        fence_moved = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence_moved)
            std::thread(follow_fences).detach();
    });
    const std::lock_guard lock(fence_mutex);
    const auto [at, added] = followed_fences.try_emplace(self);
    if (added)
        self->AddRef();
    copy_completed_value(self, at->second);
    return reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(&at->second.completed->value);
}
HRESULT STDMETHODCALLTYPE signal_fence(ID3D12Fence *self, UINT64 value) {
    const auto result =
        original<HRESULT(STDMETHODCALLTYPE *)(void *, UINT64)>(self, 10)(self, value);
    const std::lock_guard lock(fence_mutex);
    if (const auto at = followed_fences.find(self); at != followed_fences.end())
        copy_completed_value(self, at->second);
    return result;
}
ULONG STDMETHODCALLTYPE release_fence(ID3D12Fence *self) {
    using Release = ULONG(STDMETHODCALLTYPE *)(void *);
    // The follower counts the references under the same lock: in between the two releases it
    // would see ours alone, let it go itself, and the title would be told 1 for its last.
    const std::lock_guard lock(fence_mutex);
    const auto left = original<Release>(self, 2)(self);
    if (left != 1 || !followed_fences.erase(self))
        return left;
    return original<Release>(self, 2)(self);
}
HRESULT STDMETHODCALLTYPE create_fence(ID3D12Device *self, UINT64 initial, D3D12_FENCE_FLAGS flags,
                                       REFIID iid, void **fence) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
    const auto result = original<Create>(self, 36)(self, initial, flags, iid, fence);
    if (SUCCEEDED(result) && fence && *fence)
        console_fence(*fence);
    return result;
}
HRESULT STDMETHODCALLTYPE create_command_list_desktop(ID3D12Device *self, UINT node,
                                                      D3D12_COMMAND_LIST_TYPE type,
                                                      ID3D12CommandAllocator *allocator,
                                                      ID3D12PipelineState *state, REFIID,
                                                      void **list) {
    if (!list)
        return E_POINTER;
    List *host = nullptr;
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, D3D12_COMMAND_LIST_TYPE,
                                                ID3D12CommandAllocator *, ID3D12PipelineState *,
                                                REFIID, void **);
    HRESULT result;
    {
        const AsHostObject host_allocator(allocator);
        result = original<Create>(self, 12)(self, node, host_list_type(static_cast<UINT>(type)),
                                            allocator, host_pipeline(state), IID_PPV_ARGS(&host));
    }
    *list = SUCCEEDED(result) ? make_list_proxy(host, static_cast<UINT>(type)) : nullptr;
    if (std::getenv("XV_D3D_TRACE"))
        std::fprintf(stderr,
                     "[Runtime] CreateCommandList node %u type %d allocator %p -> %p (host %p): "
                     "0x%08lx\n",
                     node, static_cast<int>(type), static_cast<void *>(allocator),
                     SUCCEEDED(result) ? *list : nullptr, static_cast<void *>(host),
                     static_cast<unsigned long>(result));
    return result;
}
HRESULT STDMETHODCALLTYPE create_command_list_1(ID3D12Device *self, UINT node,
                                                D3D12_COMMAND_LIST_TYPE type,
                                                D3D12_COMMAND_LIST_FLAGS flags, REFIID,
                                                void **list) {
    if (!list)
        return E_POINTER;
    List *host = nullptr;
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, D3D12_COMMAND_LIST_TYPE,
                                                D3D12_COMMAND_LIST_FLAGS, REFIID, void **);
    const auto result = original<Create>(self, 51)(
        self, node, host_list_type(static_cast<UINT>(type)), flags, IID_PPV_ARGS(&host));
    *list = SUCCEEDED(result) ? make_list_proxy(host, static_cast<UINT>(type)) : nullptr;
    return result;
}
template <std::size_t Index>
HRESULT STDMETHODCALLTYPE unknown_device_method(void *, void *first, void *second) {
    std::fprintf(stderr,
                 "[Runtime] unimplemented Direct3D 12 call: device slot %zu (%p, %p) from %s\n",
                 Index, first, second, detail::guest_location(_ReturnAddress()).c_str());
    std::fflush(stderr);
    return E_NOTIMPL;
}
D3D12_RESOURCE_DESC host_resource_desc(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc) {
    auto host = desc;
    host.Flags = static_cast<D3D12_RESOURCE_FLAGS>(host.Flags & 0xff);
    host.Format = host_format(host.Format, true);
    if (host.Flags &
        (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        host.Format = target_format(host.Format);
    if (host.Layout >= 0x100)
        host.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    host_resource_format(device, host);
    return host;
}
HRESULT STDMETHODCALLTYPE create_placed_resource(ID3D12Device *self, ID3D12Heap *heap,
                                                 UINT64 offset, const D3D12_RESOURCE_DESC *desc,
                                                 D3D12_RESOURCE_STATES state,
                                                 const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                 void **resource) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, ID3D12Heap *, UINT64,
                                                const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
                                                const D3D12_CLEAR_VALUE *, REFIID, void **);
    D3D12_RESOURCE_DESC host{};
    if (desc)
        host = host_resource_desc(self, *desc);
    D3D12_CLEAR_VALUE cleared{}, cleared_host{};
    clear = host_clear_value(self, host_clear(clear, cleared), host.Flags, cleared_host);
    const auto result = original<Create>(self, 29)(self, heap, offset, desc ? &host : nullptr,
                                                   host_state(state), clear, iid, resource);
    if (SUCCEEDED(result) && resource && *resource) {
        console_resource(*resource);
        track_buffer(static_cast<ID3D12Resource *>(*resource));
        mappable_resource(*resource);
    }
    return result;
}
HRESULT STDMETHODCALLTYPE create_reserved_resource(ID3D12Device *self,
                                                   const D3D12_RESOURCE_DESC *desc,
                                                   D3D12_RESOURCE_STATES state,
                                                   const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                   void **resource) {
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
                                     const D3D12_CLEAR_VALUE *, REFIID, void **);
    D3D12_RESOURCE_DESC host{};
    if (desc)
        host = host_resource_desc(self, *desc);
    D3D12_CLEAR_VALUE cleared_host{};
    clear = host_clear_value(self, clear, host.Flags, cleared_host);
    const auto result = original<Create>(self, 30)(self, desc ? &host : nullptr, host_state(state),
                                                   clear, iid, resource);
    if (SUCCEEDED(result) && resource && *resource) {
        console_resource(*resource);
        track_buffer(static_cast<ID3D12Resource *>(*resource));
        mappable_resource(*resource);
    }
    return result;
}
HRESULT STDMETHODCALLTYPE create_graphics_pipeline_x(ID3D12Device *self,
                                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                     UINT, const void *, REFIID iid, void **state) {
    return deferred_graphics_pipeline(self, desc, iid, state);
}
HRESULT STDMETHODCALLTYPE ignored_device_method(void *) { return S_OK; }
template <int Kind>
HRESULT STDMETHODCALLTYPE deserialize_pipeline(ID3D12Device *self, const std::uint64_t *state,
                                               REFIID iid, void **pipeline) {
    if (pipeline)
        *pipeline = nullptr;
    static std::atomic<int> seen{0};
    const int index = seen++;
    // A Series title is told the cache is not there, as on a console that has none: it then
    // makes its pipelines from the shaders it ships, which are translated, where the cache's
    // would draw nothing. XV_PSO_CACHE takes the cache's all the same, XV_PSO_NOTIMPL refuses
    // them for an Xbox One title too.
    if (static const bool refused = std::getenv("XV_PSO_NOTIMPL") != nullptr ||
                                    (console == Target::scarlett && !std::getenv("XV_PSO_CACHE"));
        refused)
        return E_NOTIMPL;
    const auto readable = [](std::uint64_t address, std::size_t bytes) {
        MEMORY_BASIC_INFORMATION info{};
        return address > 0x10000 &&
               VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
               info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
               address + bytes <=
                   reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
    };
    if (index == 0) {
        std::fprintf(stderr,
                     "[Runtime] Deserialize%sPipelineStateX from %s: console pipeline caches are "
                     "not read yet, such pipelines do nothing\n",
                     Kind ? "Compute" : "Graphics",
                     detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    // XV_DS_TIME: when each of the first ones comes, and on which thread
    if (std::getenv("XV_DS_TIME") && index < 400) {
        std::fprintf(stderr, "[Time] at %llu ms thread %lu Deserialize%s %d\n", GetTickCount64(),
                     GetCurrentThreadId(), Kind ? "Compute" : "Graphics", index);
        std::fflush(stderr);
    }
    // XV_SHADER_CODE=<folder>: the state and each of its parts, under `name`
    const auto dump_parts = [&](const std::string &name) {
        if (!state || !readable(reinterpret_cast<std::uint64_t>(state), 0x100))
            return;
        if (auto *const file = std::fopen((name + ".bin").c_str(), "wb")) {
            std::fwrite(state, 1, 0x100, file);
            std::fclose(file);
        }
        // the root signature its programs are read with
        if (const auto part = signature_part(reinterpret_cast<const void *>(state[0]));
            !part.empty())
            if (auto *const file = std::fopen((name + ".rts0").c_str(), "wb")) {
                std::fwrite(part.data(), 1, part.size(), file);
                std::fclose(file);
            }
        for (int word = 0; word < 32; ++word)
            if (readable(state[word], 16)) {
                MEMORY_BASIC_INFORMATION info{};
                VirtualQuery(reinterpret_cast<void *>(state[word]), &info, sizeof info);
                const auto room = reinterpret_cast<std::uint64_t>(info.BaseAddress) +
                                  info.RegionSize - state[word];
                const auto length = word + 1 < 32 && state[word + 1] && state[word + 1] <= room &&
                                            state[word + 1] < (64u << 20)
                                        ? state[word + 1]
                                        : std::min<std::uint64_t>(room, 0x1000);
                if (auto *const file =
                        std::fopen((name + "_" + std::to_string(word) + ".bin").c_str(), "wb")) {
                    std::fwrite(reinterpret_cast<const void *>(state[word]), 1, length, file);
                    std::fclose(file);
                }
            }
    };
    const auto *const dump = std::getenv("XV_SHADER_CODE");
    if (dump && index < 6)
        dump_parts(std::string(dump) + (Kind ? "/pso_c_" : "/pso_g_") + std::to_string(index));
    if (!state || !pipeline || !readable(reinterpret_cast<std::uint64_t>(state), 8) ||
        signature_part(reinterpret_cast<const void *>(state[0])).empty())
        return E_NOTIMPL;
    auto *const signature = reinterpret_cast<ID3D12RootSignature *>(state[0]);
    if (Kind) {
        const auto shader = modules::empty_compute_shader();
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = signature;
        desc.CS = {shader.data(), shader.size()};
        using Create = HRESULT(STDMETHODCALLTYPE *)(
            void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
        const auto made =
            shader.empty() ? E_NOTIMPL : original<Create>(self, 11)(self, &desc, iid, pipeline);
        if (SUCCEEDED(made))
            lost_pipeline("deserialized compute", pipeline, signature);
        return made;
    }
    auto vertex = modules::empty_vertex_shader(), pixel = modules::empty_pixel_shader();
    if (vertex.empty() || pixel.empty())
        return E_NOTIMPL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    // The state's parts, each a pointer and its length: the programs begin with hashes
    // (0xd580....) and the vertex program is the one that exports a position. The part
    // with 0x1000 at 4 and ~0 at 0x1c has the formats of the targets as bytes from 0x10,
    // the depth format at 0x24, how many targets at 0x25, and the input layout from 0x4c.
    // Where the programs are translated and the host's compiler takes them the pipeline is
    // made of them (one without a pixel program draws depth alone); its blend, depth and
    // rasterizer states are not read yet (XV_PSO_STAND_IN: never).
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;
    std::shared_ptr<const HeapUses> uses; // set: the pipeline is made of the title's programs
    std::string stopped_by;               // XV_D3D_LOST: what stops each of its programs
    if (!std::getenv("XV_PSO_STAND_IN")) {
        using Words = std::span<const std::uint32_t>;
        Words programs[2]{}; // vertex, pixel
        // what each binds, which is the part after it: records of eight words under a
        // header of four that begins with 2
        std::span<const std::uint8_t> records[2];
        std::span<const std::uint8_t> layout;
        for (int word = 1;
             word + 1 < 32 && readable(reinterpret_cast<std::uint64_t>(state), 8 * (word + 2));
             ++word) {
            const auto length = state[word + 1];
            if (length < 0x40 || length > (1u << 20) || !readable(state[word], length))
                continue;
            const auto *const words = reinterpret_cast<const std::uint32_t *>(state[word]);
            if (words[0] >> 16 == 0xd580) {
                bool position = false;
                for (std::size_t n = 0; n + 1 < length / 4 && words[n] != 0xbf810000; ++n)
                    position |= words[n] >> 26 == 0x3e && (words[n] >> 4 & 0x3f) == 12;
                programs[position ? 0 : 1] = {words, static_cast<std::size_t>(length / 4)};
                if (word + 3 < 32 && state[word + 3] >= 16 && state[word + 3] < (1u << 20) &&
                    readable(state[word + 2], state[word + 3]) &&
                    *reinterpret_cast<const std::uint32_t *>(state[word + 2]) == 2)
                    records[position ? 0 : 1] = {
                        reinterpret_cast<const std::uint8_t *>(state[word + 2]),
                        static_cast<std::size_t>(state[word + 3])};
            } else if (words[1] == 0x1000 && words[7] == ~0u) {
                layout = {reinterpret_cast<const std::uint8_t *>(state[word]),
                          static_cast<std::size_t>(length)};
            }
        }
        static std::mutex mutex;
        static std::map<std::uint64_t, std::vector<std::uint8_t>> made;
        static std::atomic<unsigned> real{0}, stood{0};
        // XV_PSO_ALL: of every pipeline, its root signature's address and the records of
        // its two programs, in <XV_SHADER_CODE>/pso_all.bin; each signature once, as
        // sig_<address>.rts0
        if (dump && std::getenv("XV_PSO_ALL")) {
            static std::set<const void *> written;
            const std::lock_guard lock(mutex);
            if (auto *const file = std::fopen((std::string(dump) + "/pso_all.bin").c_str(), "ab")) {
                const auto address = reinterpret_cast<std::uint64_t>(signature);
                std::fwrite(&address, 8, 1, file);
                for (const auto &part : records) {
                    const auto size = static_cast<std::uint32_t>(part.size());
                    std::fwrite(&size, 4, 1, file);
                    std::fwrite(part.data(), 1, part.size(), file);
                }
                std::fclose(file);
            }
            if (written.insert(signature).second) {
                char name[64];
                std::snprintf(name, sizeof name, "/sig_%llx.rts0",
                              reinterpret_cast<unsigned long long>(signature));
                const auto part = signature_part(signature);
                if (auto *const file = std::fopen((std::string(dump) + name).c_str(), "wb")) {
                    std::fwrite(part.data(), 1, part.size(), file);
                    std::fclose(file);
                }
            }
        }
        // what stops each program, and how many pipelines each of those reasons stops
        static std::map<std::uint64_t, std::string> stopped;
        static std::map<std::string, unsigned> reasons;
        const auto root = signature_part(signature);
        const auto shader = [&](modules::ShaderStage stage, Words program,
                                std::string &reason) -> std::span<const std::uint8_t> {
            reason = "no program found";
            if (program.empty())
                return {};
            std::uint64_t hash = 0xcbf29ce484222325ull ^ static_cast<std::uint64_t>(stage);
            const auto mix = [&](const void *data, std::size_t bytes) {
                for (std::size_t i = 0; i < bytes; ++i)
                    hash = (hash ^ static_cast<const std::uint8_t *>(data)[i]) * 0x100000001b3ull;
            };
            mix(program.data(), program.size_bytes());
            mix(root.data(), root.size());
            mix(layout.data(), layout.size());
            const auto &bound = records[stage == modules::ShaderStage::vertex ? 0 : 1];
            mix(bound.data(), bound.size());
            {
                const std::lock_guard lock(mutex);
                if (const auto found = made.find(hash); found != made.end()) {
                    reason = stopped[hash];
                    return found->second;
                }
            }
            auto compiled =
                modules::console_program_shader(stage, program, root, layout, &reason, bound);
            // a compiler's complaint is long and has the line in it: its first words tell
            if (reason.size() > 90)
                reason.resize(90);
            const std::lock_guard lock(mutex);
            stopped[hash] = reason;
            return made.emplace(hash, std::move(compiled)).first->second;
        };
        std::string why_vertex, why_pixel;
        const auto real_vertex = shader(modules::ShaderStage::vertex, programs[0], why_vertex);
        const auto real_pixel = shader(modules::ShaderStage::pixel, programs[1], why_pixel);
        {
            const std::lock_guard lock(mutex);
            if (real_vertex.empty())
                ++reasons["vertex: " + why_vertex];
            if (real_pixel.empty())
                ++reasons["pixel: " + why_pixel];
        }
        stopped_by =
            (real_vertex.empty() ? " vertex: " + why_vertex + ";" : "") +
            (real_pixel.empty() && !programs[1].empty() ? " pixel: " + why_pixel + ";" : "");
        // XV_PSO_WHY=<text>: the parts of the first few pipelines that such a reason stops,
        // as pso_w_<n>, with the reasons in pso_w_<n>.why
        if (const auto *const wanted = std::getenv("XV_PSO_WHY"); wanted && dump) {
            static std::atomic<int> dumped{0};
            const auto both = "vertex: " + (real_vertex.empty() ? why_vertex : "made") +
                              "; pixel: " + (real_pixel.empty() ? why_pixel : "made");
            if (both.find(wanted) != std::string::npos && dumped < 400) {
                // one of each pair of programs is enough
                static std::set<std::pair<const void *, const void *>> seen;
                bool fresh = false;
                {
                    const std::lock_guard lock(mutex);
                    fresh = seen.insert({programs[0].data(), programs[1].data()}).second;
                }
                if (const int number = fresh ? dumped++ : 8; number < 8) {
                    const auto name = std::string(dump) + "/pso_w_" + std::to_string(number);
                    dump_parts(name);
                    if (auto *const file = std::fopen((name + ".why").c_str(), "wb")) {
                        std::fputs(both.c_str(), file);
                        std::fclose(file);
                    }
                }
            }
        }
        const auto at32 = [&](std::size_t at) {
            std::uint32_t value = 0;
            if (at + 4 <= layout.size())
                std::memcpy(&value, layout.data() + at, 4);
            return value;
        };
        if (!real_vertex.empty() && (!real_pixel.empty() || programs[1].empty()) &&
            layout.size() >= 0x50 && heap_signature(self)) {
            vertex = real_vertex, pixel = real_pixel;
            // what the two programs' records name, and the parameters their registers hold
            auto reads = std::make_shared<HeapUses>();
            reads->made = why_vertex + " " + why_pixel;
            for (std::size_t index = 0; index < 2; ++index)
                for (std::size_t at = 16; at + 32 <= records[index].size(); at += 32) {
                    std::uint32_t words[6];
                    std::memcpy(words, records[index].data() + at, sizeof words);
                    if (words[0] != 0x41)
                        continue;
                    const auto in = words[5] >> 8 & 0xff;
                    if (words[1] == 2)
                        reads->stages[index].samplers.push_back(in);
                    else if (words[1] == 0x300 || words[1] == 0x302 || words[1] == 0x303)
                        reads->stages[index].uses.push_back(
                            {in, words[2] / 8,
                             words[1] == 0x300   ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                             : words[1] == 0x303 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                                                 : D3D12_DESCRIPTOR_RANGE_TYPE_CBV});
                }
            const auto at_root = [&](std::size_t at) {
                std::uint32_t value = 0;
                if (at + 4 <= root.size())
                    std::memcpy(&value, root.data() + at, 4);
                return value;
            };
            std::uint32_t reg = 8;
            for (std::uint32_t p = 0, count = std::min(at_root(4), 64u); p < count; ++p) {
                const auto entry = at_root(8) + 12 * p;
                const auto type = at_root(entry);
                const auto words = type == 0   ? 1u
                                   : type == 1 ? at_root(at_root(entry + 8) + 8)
                                               : 2u;
                if (type <= 1)
                    for (auto &stage : reads->stages)
                        stage.entries.push_back({type == 0 ? 1 : 5, reg, words, p});
                reg += words;
            }
            uses = std::move(reads);
            std::size_t at = 0x50;
            const auto count = std::min(at32(0x4c), 32u);
            names.reserve(count);
            for (std::uint32_t n = 0; n < count; ++n) {
                const auto length = at32(at);
                if (!length || length > 64 || at + 4 + length + 24 > layout.size())
                    break;
                names.emplace_back(reinterpret_cast<const char *>(layout.data()) + at + 4,
                                   length - 1);
                at += 4 + length;
                elements.push_back(
                    {names.back().c_str(), at32(at), static_cast<DXGI_FORMAT>(at32(at + 4)),
                     at32(at + 8), at32(at + 12),
                     static_cast<D3D12_INPUT_CLASSIFICATION>(at32(at + 16)), at32(at + 20)});
                at += 24;
            }
            desc.InputLayout = {elements.data(), static_cast<UINT>(elements.size())};
            desc.NumRenderTargets = std::min<UINT>(layout[0x25], 8);
            for (UINT target = 0; target < desc.NumRenderTargets; ++target)
                desc.RTVFormats[target] =
                    target_format(host_format(static_cast<DXGI_FORMAT>(layout[0x10 + target])));
            desc.DSVFormat = host_format(static_cast<DXGI_FORMAT>(layout[0x24]));
            for (auto &target : desc.BlendState.RenderTarget)
                target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            ++real;
        } else {
            ++stood;
        }
        if (const auto all = real + stood; (all & (all - 1)) == 0) {
            std::fprintf(stderr,
                         "[Runtime] pipelines of the title's cache so far: %u made of its "
                         "programs, %u that draw nothing%c",
                         real.load(), stood.load(), 10);
            const std::lock_guard lock(mutex);
            for (const auto &[reason, count] : reasons)
                std::fprintf(stderr, "[Runtime]   %u: %s%c", count, reason.c_str(), 10);
            std::fflush(stderr);
        }
    }
    desc.pRootSignature = uses ? heap_signature(self) : signature;
    desc.VS = {vertex.data(), vertex.size()};
    desc.PS = {pixel.data(), pixel.size()};
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc.Count = 1;
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *,
                                                REFIID, void **);
    auto result = original<Create>(self, 10)(self, &desc, iid, pipeline);
    // one of the title's programs that the host turns down: the one that draws nothing
    if (FAILED(result) && desc.InputLayout.NumElements) {
        static std::atomic<unsigned> refused{0};
        if (const auto count = ++refused; (count & (count - 1)) == 0) {
            std::fprintf(stderr,
                         "[Runtime] %u pipelines of the title's cache made of its programs "
                         "are turned down by the host (0x%08lx): they draw nothing%c",
                         count, static_cast<unsigned long>(result), 10);
            report_messages();
            std::fflush(stderr);
        }
        const auto empty_vertex = modules::empty_vertex_shader(),
                   empty_pixel = modules::empty_pixel_shader();
        desc.VS = {empty_vertex.data(), empty_vertex.size()};
        desc.PS = {empty_pixel.data(), empty_pixel.size()};
        desc.InputLayout = {};
        desc.pRootSignature = signature;
        uses.reset();
        desc.NumRenderTargets = 0;
        for (auto &format : desc.RTVFormats)
            format = DXGI_FORMAT_UNKNOWN;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        result = original<Create>(self, 10)(self, &desc, iid, pipeline);
    }
    // the title derives its pipelines from this one (CreateDerivedGraphicsPipelineStateX)
    if (SUCCEEDED(result))
        lost_pipeline(("deserialized graphics" + (uses ? std::string() : ":" + stopped_by)).c_str(),
                      pipeline, signature);
    if (SUCCEEDED(result) && *pipeline)
        keep_pipeline(*pipeline, desc);
    if (SUCCEEDED(result) && *pipeline && uses) {
        const std::lock_guard lock(kept_mutex);
        heap_pipelines[*pipeline] = uses;
    }
    if (FAILED(result)) {
        std::fprintf(stderr, "[Runtime] a pipeline that draws nothing: 0x%08lx%c",
                     static_cast<unsigned long>(result), 10);
        report_messages();
    }
    return result;
}
void STDMETHODCALLTYPE gpu_hardware_configuration(void *, std::uint64_t *configuration) {
    if (!configuration)
        return;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    configuration[0] = static_cast<std::uint64_t>(frequency.QuadPart);
    configuration[1] = console == Target::scarlett ? 5 : 0;
}
template <std::size_t... Index>
std::vector<std::pair<std::size_t, Slot>> unknown_device_methods(std::index_sequence<Index...>) {
    return {{host_device_slots + Index,
             reinterpret_cast<Slot>(&unknown_device_method<host_device_slots + Index>)}...};
}
HRESULT STDMETHODCALLTYPE create_committed_resource_2(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
    void *session, REFIID iid, void **resource) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1 *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, void *, REFIID, void **);
    D3D12_RESOURCE_DESC1 host_desc{};
    if (desc) {
        host_desc = *desc;
        host_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(host_desc.Flags & 0xff);
        host_desc.Format = host_format(host_desc.Format, true);
        if (host_desc.Flags &
            (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            host_desc.Format = target_format(host_desc.Format);
        if (host_desc.Layout >= 0x100)
            host_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        host_resource_format(self, host_desc);
        if (host_desc.Format == 187 || host_desc.Format == 188) {
            host_desc.Format = static_cast<DXGI_FORMAT>(host_desc.Format + 2);
            host_desc.Alignment = 0; // the host has no small alignment for these
            // The console takes a mip region as large as the texture, one value for all of
            // it. The host stops at half: its map is then 2x2 where the title expects 1x1.
            auto &region = host_desc.SamplerFeedbackMipRegion;
            region.Width = std::min<UINT>(region.Width, static_cast<UINT>(host_desc.Width / 2));
            region.Height = std::min(region.Height, host_desc.Height / 2);
            if (host_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                region.Depth = 0;
            // The host wants as many mips as the texture the map is paired with later, where
            // the console takes one: a full chain, which is what a texture worth feedback has
            if (host_desc.MipLevels == 1)
                host_desc.MipLevels = static_cast<UINT16>(
                    std::bit_width(std::max<std::uint64_t>(host_desc.Width, host_desc.Height)));
        }
    }
    if (state == static_cast<D3D12_RESOURCE_STATES>(0x8c3))
        state = D3D12_RESOURCE_STATE_GENERIC_READ;
    if (desc)
        host_rules(heap, host_desc.Flags, state);
    D3D12_CLEAR_VALUE cleared{}, cleared_host{};
    clear = host_clear_value(self, host_clear(clear, cleared), host_desc.Flags, cleared_host);
    const auto result = original<Create>(self, 69)(self, heap, flags, desc ? &host_desc : nullptr,
                                                   state, clear, session, iid, resource);
    if (SUCCEEDED(result) && resource && *resource) {
        console_resource(*resource);
        track_buffer(static_cast<ID3D12Resource *>(*resource));
    }
    if (FAILED(result) && desc) {
        std::fprintf(stderr,
                     "[Runtime] CreateCommittedResource2 dimension %d %llux%ux%u mips %u format "
                     "%d flags 0x%x state 0x%x: 0x%08lx\n",
                     desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize,
                     desc->MipLevels, desc->Format, desc->Flags, state,
                     static_cast<unsigned long>(result));
        report_messages();
    }
    return result;
}
void STDMETHODCALLTYPE create_feedback_view(ID3D12Device *self, ID3D12Resource *target,
                                            ID3D12Resource *feedback,
                                            const D3D12_UNORDERED_ACCESS_VIEW_DESC *,
                                            D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    using Create = void(STDMETHODCALLTYPE *)(void *, ID3D12Resource *, ID3D12Resource *,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
    original<Create>(self, 71)(self, target, feedback, host_handle(handle));
    mark_host(handle);
    const std::lock_guard lock(feedback_mutex);
    feedback_texture[feedback] = target;
}
void STDMETHODCALLTYPE copyable_footprints(ID3D12Device *self, const D3D12_RESOURCE_DESC *desc,
                                           UINT first, UINT count, UINT64 offset,
                                           D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows,
                                           UINT64 *row_sizes, UINT64 *total) {
    using Get =
        void(STDMETHODCALLTYPE *)(void *, const D3D12_RESOURCE_DESC *, UINT, UINT, UINT64,
                                  D3D12_PLACED_SUBRESOURCE_FOOTPRINT *, UINT *, UINT64 *, UINT64 *);
    D3D12_RESOURCE_DESC host{};
    if (desc) {
        host = *desc;
        host.Flags = static_cast<D3D12_RESOURCE_FLAGS>(host.Flags & 0xff);
        if (host.Layout >= 0x100)
            host.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        host.Alignment = 0;
        host_resource_format(self, host);
    }
    if (console == Target::durango && desc && count && count <= 16384) {
        // The Xbox One has rows and subresources at multiples of 1024 bytes
        // (D3D12XBOX_TEXTURE_DATA_PITCH_ALIGNMENT), which titles also write by without asking.
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> placed(count);
        std::vector<UINT> lines(count);
        std::vector<UINT64> sizes(count);
        UINT64 bytes = 0;
        original<Get>(self, 38)(self, &host, first, count, 0, placed.data(), lines.data(),
                                sizes.data(), &bytes);
        if (bytes != ~0ull) {
            UINT64 end = 0;
            for (UINT i = 0; i < count; ++i) {
                const auto pitch = (sizes[i] + 1023) & ~1023ull;
                const auto start = (end + 1023) & ~1023ull;
                placed[i].Offset = offset + start;
                placed[i].Footprint.RowPitch = static_cast<UINT>(pitch);
                const auto slices = std::max(placed[i].Footprint.Depth, 1u);
                end = start + pitch * lines[i] * (slices - 1) +
                      pitch * (std::max(lines[i], 1u) - 1) + sizes[i];
            }
            if (layouts)
                std::copy(placed.begin(), placed.end(), layouts);
            if (rows)
                std::copy(lines.begin(), lines.end(), rows);
            if (row_sizes)
                std::copy(sizes.begin(), sizes.end(), row_sizes);
            if (total)
                *total = end;
            return;
        }
    }
    original<Get>(self, 38)(self, desc ? &host : nullptr, first, count, offset, layouts, rows,
                            row_sizes, total);
    if (static std::atomic<bool> shown{false};
        desc && total && *total == ~0ull && !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] GetCopyableFootprints: the host has no layout for dimension %d "
                     "%llux%ux%u mips %u format %d samples %u layout %d flags 0x%x\n",
                     desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize,
                     desc->MipLevels, desc->Format, desc->SampleDesc.Count, desc->Layout,
                     desc->Flags);
        std::fflush(stderr);
    }
}
HRESULT STDMETHODCALLTYPE device_removed_reason(ID3D12Device *self) {
    const auto reason = original<HRESULT(STDMETHODCALLTYPE *)(void *)>(self, 37)(self);
    if (static std::atomic<bool> shown{false}; FAILED(reason) && !shown.exchange(true)) {
        std::fprintf(stderr, "[Runtime] the host removed the Direct3D 12 device: 0x%08lx\n",
                     static_cast<unsigned long>(reason));
        report_failure();
        std::fflush(stderr);
    }
    return reason;
}
HRESULT STDMETHODCALLTYPE create_heap(ID3D12Device *self, const D3D12_HEAP_DESC *desc, REFIID iid,
                                      void **heap) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_HEAP_DESC *, REFIID, void **);
    D3D12_HEAP_DESC host{};
    if (desc) {
        host = *desc;
        host.Flags = static_cast<D3D12_HEAP_FLAGS>(host.Flags & 0xfff);
        if (host.Alignment != 0 && host.Alignment != 0x10000 && host.Alignment != 0x400000)
            host.Alignment = host.Alignment > 0x10000 ? 0x400000 : 0x10000;
        host.SizeInBytes = (host.SizeInBytes + 0xffff) & ~0xffffull;
    }
    auto result = original<Create>(self, 28)(self, desc ? &host : nullptr, iid, heap);
    if (FAILED(result) && desc) {
        // once more with nothing but the size and the kind of heap
        D3D12_HEAP_DESC plain{};
        plain.SizeInBytes = host.SizeInBytes;
        plain.Properties.Type = host.Properties.Type >= 1 && host.Properties.Type <= 3
                                    ? host.Properties.Type
                                    : D3D12_HEAP_TYPE_DEFAULT;
        result = original<Create>(self, 28)(self, &plain, iid, heap);
        std::fprintf(stderr,
                     "[Runtime] CreateHeap of %llu bytes, type %d page %d pool %d, alignment "
                     "0x%llx, flags 0x%x: as a plain heap 0x%08lx\n",
                     desc->SizeInBytes, desc->Properties.Type, desc->Properties.CPUPageProperty,
                     desc->Properties.MemoryPoolPreference, desc->Alignment, desc->Flags,
                     static_cast<unsigned long>(result));
        if (FAILED(result))
            report_messages();
    }
    return result;
}
std::mutex argument_kinds_mutex;
std::map<const void *, std::uint32_t> argument_kinds_of;
std::map<const void *, RecordLayout> record_layout_of; // under argument_kinds_mutex
bool record_layout(const void *signature, RecordLayout &layout) {
    const std::lock_guard lock(argument_kinds_mutex);
    const auto found = record_layout_of.find(signature);
    if (found == record_layout_of.end())
        return false;
    layout = found->second;
    return true;
}
std::uint32_t argument_kinds(const void *signature) {
    const std::lock_guard lock(argument_kinds_mutex);
    const auto found = argument_kinds_of.find(signature);
    return found == argument_kinds_of.end() ? 0 : found->second;
}
HRESULT STDMETHODCALLTYPE create_command_signature(ID3D12Device *self,
                                                   const D3D12_COMMAND_SIGNATURE_DESC *desc,
                                                   ID3D12RootSignature *root, REFIID iid,
                                                   void **signature) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_COMMAND_SIGNATURE_DESC *,
                                                ID3D12RootSignature *, REFIID, void **);
    // 104 and 105 are the console's own dispatches (DISPATCHX, DISPATCH_L2): three counts,
    // as the desktop's dispatch has, which is what the host is given. What else sets them
    // apart on the console is not known here.
    D3D12_COMMAND_SIGNATURE_DESC host{};
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> arguments;
    if (desc && desc->pArgumentDescs) {
        arguments.assign(desc->pArgumentDescs, desc->pArgumentDescs + desc->NumArgumentDescs);
        for (auto &argument : arguments)
            if (argument.Type == 104 || argument.Type == 105)
                argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        host = *desc;
        host.pArgumentDescs = arguments.data();
        desc = &host;
    }
    const auto result = original<Create>(self, 41)(self, desc, root, iid, signature);
    if (SUCCEEDED(result) && signature && *signature) {
        std::uint32_t kinds = 0;
        for (const auto &argument : arguments)
            if (argument.Type < 32)
                kinds |= 1u << argument.Type;
        // a signature made where one was let go of is this one now
        const std::lock_guard lock(argument_kinds_mutex);
        argument_kinds_of[*signature] = kinds;
        // where the draw or dispatch is in each record, and what it is (the last argument)
        UINT at = 0, kind = ~0u, where = 0;
        for (const auto &argument : arguments) {
            where = at;
            kind = argument.Type;
            switch (argument.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                at += 16;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                at += 20;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                at += 12;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                at += 4 * argument.Constant.Num32BitValuesToSet;
                break;
            default:
                at += 8;
            }
        }
        record_layout_of[*signature] = {desc ? desc->ByteStride : 0, kind, where};
    }
    if (FAILED(result) && desc) {
        std::string types;
        for (UINT i = 0; i < desc->NumArgumentDescs && desc->pArgumentDescs; ++i)
            types += ' ' + std::to_string(desc->pArgumentDescs[i].Type);
        std::fprintf(stderr,
                     "[Runtime] CreateCommandSignature stride %u, %u arguments of types%s, root "
                     "signature %p: 0x%08lx\n",
                     desc->ByteStride, desc->NumArgumentDescs, types.c_str(),
                     static_cast<void *>(root), static_cast<unsigned long>(result));
        report_messages();
    }
    return result;
}
std::uint64_t stream_key(const std::vector<std::uint8_t> &stream) {
    auto key = bytes_key(nullptr, 0);
    for (std::size_t at = 0; at + 8 <= stream.size();) {
        std::uint32_t type;
        std::memcpy(&type, stream.data() + at, 4);
        const std::size_t size = type < std::size(subobject_sizes) ? subobject_sizes[type]
                                 : type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ? 24
                                                                                  : 0;
        if (!size || at + size > stream.size())
            return 0;
        const auto *const value = stream.data() + at + 8;
        key = bytes_key(&type, sizeof type, key);
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: {
            void *signature = nullptr;
            std::memcpy(&signature, value, sizeof signature);
            const auto of = signature_key(signature);
            if (!of)
                return 0;
            key = bytes_key(&of, sizeof of, key);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
            D3D12_SHADER_BYTECODE shader{};
            std::memcpy(&shader, value, sizeof shader);
            key = bytes_key(shader.pShaderBytecode, shader.BytecodeLength,
                            bytes_key(&shader.BytecodeLength, sizeof shader.BytecodeLength, key));
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
            D3D12_INPUT_LAYOUT_DESC layout{};
            std::memcpy(&layout, value, sizeof layout);
            for (UINT n = 0; n < layout.NumElements; ++n) {
                auto element = layout.pInputElementDescs[n];
                const auto *const name = element.SemanticName ? element.SemanticName : "";
                key = bytes_key(name, std::strlen(name), key);
                element.SemanticName = nullptr;
                key = bytes_key(&element, sizeof element, key);
            }
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            if (std::any_of(value, stream.data() + at + size, [](auto byte) { return byte; }))
                return 0;
            break;
        default:
            key = bytes_key(stream.data() + at + 4, size - 4, key);
        }
        at += size;
    }
    return key;
}
HRESULT STDMETHODCALLTYPE create_pipeline_state(ID3D12Device *self,
                                                const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                                                REFIID iid, void **state) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *,
                                                REFIID, void **);
    const auto *const title_desc = desc;
    const PipelineClock clock{2};
    const auto &sizes = subobject_sizes;
    std::vector<std::uint8_t> stream;
    D3D12_PIPELINE_STATE_STREAM_DESC host{};
    // the title's vertex, pixel and compute shaders, and whether any had to be made for the
    // host: such a pipeline needs a root signature of its own, as in create_graphics_pipeline
    D3D12_SHADER_BYTECODE shaders[4] = {}; // and the mesh shader
    std::size_t shader_at[4] = {};
    bool simple_graphics = true;
    bool made = false;
    // a rectangle list: where the stream has its geometry shader and its rasterizer
    bool rectangles = false;
    std::size_t geometry_at = 0, rasterizer_at = 0;
    std::size_t signature_at = 0; // where in the stream the root signature's pointer is
    ID3D12RootSignature *from_shader = nullptr;
    std::shared_ptr<const HeapUses> uses;
    bool tried_heaps = false;
    std::string types = "stream of"; // XV_D3D_LOST: the subobjects, as the title numbers them
    std::string notes;               // and how its shaders were made for the host
    if (desc && desc->pPipelineStateSubobjectStream && console == Target::scarlett) {
        const auto *bytes = static_cast<const std::uint8_t *>(desc->pPipelineStateSubobjectStream);
        for (std::size_t at = 0; at + 8 <= desc->SizeInBytes;) {
            std::uint32_t type;
            std::memcpy(&type, bytes + at, 4);
            if (type >= std::size(sizes)) {
                if (static std::atomic<bool> shown{false}; !shown.exchange(true))
                    std::fprintf(stderr,
                                 "[Runtime] CreatePipelineState: console subobject %u, which "
                                 "ends what the host is given of the stream\n",
                                 type);
                break;
            }
            const auto size = std::min(sizes[type], desc->SizeInBytes - at);
            stream.insert(stream.end(), bytes + at, bytes + at + size);
            {
                std::uint64_t value = 0;
                if (size >= 16)
                    std::memcpy(&value, bytes + at + 8, 8);
                else if (size >= 8)
                    std::memcpy(&value, bytes + at + 4, 4);
                char text[40];
                std::snprintf(text, sizeof text, " %u:%llx", type,
                              static_cast<unsigned long long>(value));
                types += text;
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY && size >= 8) {
                D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
                std::memcpy(&topology, stream.data() + stream.size() - size + 4, 4);
                rectangles |= topology == rectangle_type;
                topology = host_topology_type(topology);
                std::memcpy(stream.data() + stream.size() - size + 4, &topology, 4);
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER && size >= 12)
                rasterizer_at = stream.size() - size + 4;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS &&
                size >= 8 + sizeof(D3D12_SHADER_BYTECODE))
                geometry_at = stream.size() - size + 8;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT && size >= 8) {
                DXGI_FORMAT depth;
                std::memcpy(&depth, stream.data() + stream.size() - size + 4, 4);
                depth = host_format(depth);
                std::memcpy(stream.data() + stream.size() - size + 4, &depth, 4);
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS && size >= 36)
                for (std::size_t target = 0; target < 8; ++target) {
                    DXGI_FORMAT format;
                    const auto at_format = stream.size() - size + 4 + 4 * target;
                    std::memcpy(&format, stream.data() + at_format, 4);
                    format = target_format(format);
                    std::memcpy(stream.data() + at_format, &format, 4);
                }
            if (type == 23 || type == 24) {
                ++type;
                std::memcpy(stream.data() + stream.size() - size, &type, 4);
            }
            const auto value_at = stream.size() - size + 8;
            const int shader = type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS   ? 0
                               : type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ? 1
                               : type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS ? 2
                               : type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ? 3
                                                                                : -1;
            if (shader >= 0 && size >= 8 + sizeof(D3D12_SHADER_BYTECODE)) {
                shader_at[shader] = value_at;
                std::memcpy(&shaders[shader], stream.data() + value_at, sizeof shaders[shader]);
            }
            if ((type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS ||
                 type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) &&
                size >= 8 + sizeof(D3D12_SHADER_BYTECODE)) {
                D3D12_SHADER_BYTECODE other{};
                std::memcpy(&other, stream.data() + value_at, sizeof other);
                simple_graphics &= !other.pShaderBytecode;
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE && size >= 16)
                signature_at = stream.size() - size + 8;
            // the console's flags
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS && size >= 8)
                std::memset(stream.data() + stream.size() - size + 4, 0, 4);
            at += size;
        }
        D3D12_SHADER_BYTECODE vertex = shaders[0], pixel = shaders[1], compute = shaders[2];
        void *signature = nullptr;
        if (signature_at)
            std::memcpy(&signature, stream.data() + signature_at, sizeof signature);
        const bool heaps = simple_graphics && !compute.pShaderBytecode &&
                           heap_shaders_wanted(self) && vertex.pShaderBytecode &&
                           pixel.pShaderBytecode && heap_layout_known(vertex) &&
                           heap_layout_known(pixel);
        tried_heaps = heaps;
        auto mesh = shaders[3];
        // a mesh shader and its pixel shader read the heaps themselves, as a vertex and pixel
        // pair does, where the mesh shader's file says what its registers hold
        const bool mesh_heaps =
            mesh.pShaderBytecode && heap_shaders_wanted(self) &&
            modules::console_only_shader(shader_bytes(mesh)) &&
            !modules::shader_heap_layout(shader_bytes(mesh)).entries.empty() &&
            (!pixel.pShaderBytecode || modules::console_only_shader(shader_bytes(pixel)));
        if (mesh.pShaderBytecode) {
            tried_heaps = mesh_heaps;
            // a mesh shader is made for Shader Model 6, and the pixel shader with it as well:
            // a pipeline cannot have both kinds of bytecode
            modules::use_heap_shaders(mesh_heaps);
            made = host_bytecode(modules::ShaderStage::mesh, mesh, modules::HostShaderModel::sm6,
                                 {}, signature);
            if (static std::atomic<bool> shown{false}; !made && !shown.exchange(true)) {
                describe_shader("mesh", shaders[3]);
                std::fprintf(stderr, "[Runtime]   console code only: %d\n",
                             modules::console_only_shader(shader_bytes(shaders[3])));
            }
            made |= host_bytecode(modules::ShaderStage::pixel, pixel, modules::HostShaderModel::sm6,
                                  {}, signature);
            modules::use_heap_shaders(false);
            if (shader_at[3])
                std::memcpy(stream.data() + shader_at[3], &mesh, sizeof mesh);
            if (mesh_heaps && made) {
                auto reads = std::make_shared<HeapUses>();
                reads->stages[0] = heap_stage(shaders[3]);
                reads->stages[1] = heap_stage(shaders[1]);
                reads->made = "a container's mesh";
                uses = std::move(reads);
                auto *const ours = heap_signature(self);
                if (!signature_at) {
                    stream.resize(stream.size() + 16);
                    const UINT type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
                    std::memcpy(stream.data() + stream.size() - 16, &type, 4);
                    signature_at = stream.size() - 8;
                }
                std::memcpy(stream.data() + signature_at, &ours, sizeof ours);
                signature = ours;
            }
        } else {
            modules::use_heap_shaders(heaps);
            made = host_graphics_pair(self, vertex, pixel,
                                      simple_graphics && !compute.pShaderBytecode, {}, signature);
            modules::use_heap_shaders(false);
        }
        if (heaps && made) {
            auto reads = std::make_shared<HeapUses>();
            reads->stages[0] = heap_stage(shaders[0]);
            reads->stages[1] = heap_stage(shaders[1]);
            reads->made = "a container's";
            uses = std::move(reads);
            auto *const ours = heap_signature(self);
            if (!signature_at) {
                stream.resize(stream.size() + 16);
                const UINT type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
                std::memcpy(stream.data() + stream.size() - 16, &type, 4);
                signature_at = stream.size() - 8;
            }
            std::memcpy(stream.data() + signature_at, &ours, sizeof ours);
            signature = ours;
        }
        const bool compute_heaps = heap_compute_shader(self, compute);
        tried_heaps |= compute_heaps;
        modules::use_heap_shaders(compute_heaps);
        const bool computes = host_bytecode(modules::ShaderStage::compute, compute,
                                            modules::HostShaderModel::sm5, {}, signature);
        modules::use_heap_shaders(false);
        if (computes && compute_heaps) {
            uses = compute_heap_uses(shaders[2]);
            auto *const ours = heap_signature(self);
            if (!signature_at) {
                stream.resize(stream.size() + 16);
                const UINT type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
                std::memcpy(stream.data() + stream.size() - 16, &type, 4);
                signature_at = stream.size() - 8;
            }
            std::memcpy(stream.data() + signature_at, &ours, sizeof ours);
            signature = ours;
        }
        made |= computes;
        if (made && std::getenv("XV_D3D_LOST")) {
            notes = ":";
            for (int index = 0; index < 3; ++index)
                if (shaders[index].pShaderBytecode &&
                    modules::console_only_shader(shader_bytes(shaders[index])))
                    notes += " " + modules::host_shader_note(
                                       static_cast<modules::ShaderStage>(index),
                                       shader_bytes(shaders[index]), uses != nullptr);
        }
        const D3D12_SHADER_BYTECODE translated[] = {vertex, pixel, compute};
        for (std::size_t index = 0; index < std::size(translated); ++index)
            if (shader_at[index])
                std::memcpy(stream.data() + shader_at[index], &translated[index], sizeof vertex);
        // the fourth corner of each rectangle, as in create_graphics_pipeline
        if (rectangles && simple_graphics && vertex.pShaderBytecode) {
            const auto corner = modules::rectangle_shader(shader_bytes(vertex));
            if (corner.empty()) {
                report_half_rectangles();
            } else {
                if (!geometry_at) {
                    stream.resize(stream.size() + 24);
                    const UINT type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS;
                    std::memcpy(stream.data() + stream.size() - 24, &type, 4);
                    geometry_at = stream.size() - 16;
                }
                const D3D12_SHADER_BYTECODE geometry{corner.data(), corner.size()};
                std::memcpy(stream.data() + geometry_at, &geometry, sizeof geometry);
                if (rasterizer_at) {
                    const auto cull = D3D12_CULL_MODE_NONE;
                    std::memcpy(stream.data() + rasterizer_at + 4, &cull, 4);
                }
            }
        }
        if (made && !signature &&
            (from_shader = shader_root_signature(self, !shaders[2].pShaderBytecode,
                                                 {shaders[0], shaders[1], shaders[2]}))) {
            if (!signature_at) {
                stream.resize(stream.size() + 16);
                signature_at = stream.size() - 8;
            }
            std::memcpy(stream.data() + signature_at, &from_shader, sizeof from_shader);
        }
        host = {stream.size(), stream.data()};
        desc = &host;
    } else if (desc && desc->pPipelineStateSubobjectStream) {
        // an Xbox One stream is the host's as it is, but for its formats
        const auto *bytes = static_cast<const std::uint8_t *>(desc->pPipelineStateSubobjectStream);
        stream.assign(bytes, bytes + desc->SizeInBytes);
        host = {stream.size(), stream.data()};
        desc = &host;
    }
    // the formats it draws to, the host's (see host_format), in the host's numbering of the
    // subobjects: D3D12_RT_FORMAT_ARRAY's eight formats, and the depth stencil format
    for (std::size_t at = 0; desc == &host && at + 8 <= stream.size();) {
        std::uint32_t type;
        std::memcpy(&type, stream.data() + at, 4);
        const std::size_t size = type < std::size(sizes)                          ? sizes[type]
                                 : type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ? 24
                                                                                  : 0;
        if (!size || at + size > stream.size())
            break;
        const bool depth = type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT;
        if (depth || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
            for (std::size_t slot = 0; slot < (depth ? 1u : 8u); ++slot) {
                DXGI_FORMAT format;
                std::memcpy(&format, stream.data() + at + 4 + slot * 4, sizeof format);
                format = host_format(self, format,
                                     depth ? FormatUse::depth_view : FormatUse::target_view);
                std::memcpy(stream.data() + at + 4 + slot * 4, &format, sizeof format);
            }
        at += size;
    }
    // the host driver's blob of it, kept by what the stream is made of
    const auto key = desc == &host ? stream_key(stream) : 0;
    HRESULT result = E_FAIL;
    if (key && try_load_stream_pso_library(self, key, host, iid, state)) {
        result = S_OK;
    } else {
        if (key) {
            stream.resize(stream.size() + 24);
            const UINT type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO;
            std::memcpy(stream.data() + stream.size() - 24, &type, 4);
            host = {stream.size(), stream.data()};
        }
        const HostClock timed{2};
        D3D12_CACHED_PIPELINE_STATE unused{};
        auto &cached = key ? *reinterpret_cast<D3D12_CACHED_PIPELINE_STATE *>(stream.data() +
                                                                              stream.size() - 16)
                           : unused;
        result = with_driver_blob(key, cached, state, [&] {
            return original<Create>(self, 47)(self, desc, host_d3d12_iid(iid), state);
        });
        if (SUCCEEDED(result) && state && *state && key)
            store_pso_in_library(self, key, *state);
    }
    if (retry_without_heaps(result, tried_heaps)) {
        if (from_shader)
            from_shader->Release();
        heap_shaders_refused = true;
        const auto again = create_pipeline_state(self, title_desc, iid, state);
        heap_shaders_refused = false;
        return again;
    }
    if (SUCCEEDED(result) && state && *state && uses) {
        const std::lock_guard lock(kept_mutex);
        heap_pipelines[*state] = uses;
    }
    if (SUCCEEDED(result) && state) {
        void *signature = nullptr;
        if (signature_at)
            std::memcpy(&signature, stream.data() + signature_at, sizeof signature);
        if (std::getenv("XV_D3D_LOST")) {
            types += "; as the host has it:";
            for (std::size_t at = 0; at < stream.size(); ++at) {
                char byte[4];
                std::snprintf(byte, sizeof byte, at % 4 ? "%02x" : " %02x", stream[at]);
                types += byte;
            }
        }
        lost_pipeline((types + (from_shader ? std::string(", signature from its shaders")
                                : shaders[2].pShaderBytecode ? ", compute" + notes
                                : made                       ? ", shaders made for the host" + notes
                                                             : std::string()))
                          .c_str(),
                      state, signature);
    }
    if (from_shader)
        from_shader->Release();
    if (FAILED(result)) {
        std::fprintf(stderr, "[Runtime] CreatePipelineState from a stream of %zu bytes: 0x%08lx\n",
                     desc ? desc->SizeInBytes : 0, static_cast<unsigned long>(result));
        // what the stream has, by the title's numbers, for the first few
        if (static std::atomic<int> told{0}; told++ < 3) {
            std::fprintf(stderr, "[Runtime]   %s%s\n", types.substr(0, 400).c_str(),
                         (made ? ", shaders made for the host" + notes : std::string()).c_str());
            if (debug_messages)
                report_messages();
        }
        if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 40)
            std::fprintf(stderr, "[Lost]   %s%s\n", types.c_str(),
                         (made ? ", shaders made for the host" + notes : std::string()).c_str());
        report_messages();
    }
    return result;
}
bool deferrable(REFIID iid) {
    static const bool on = [] {
        const auto *const text = std::getenv("XV_PSO_DEFER");
        return !text || *text != '0';
    }();
    return on &&
           is_any<IUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12PipelineState>(
               iid);
}
std::mutex held_mutex;
std::map<std::pair<const void *, SIZE_T>, std::weak_ptr<const std::vector<std::uint8_t>>>
    held_shaders;
D3D12_SHADER_BYTECODE hold_shader(DeferredPipeline &pipeline, const D3D12_SHADER_BYTECODE &code) {
    if (!code.pShaderBytecode || !code.BytecodeLength)
        return {};
    const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
    const std::pair key{code.pShaderBytecode, code.BytecodeLength};
    std::shared_ptr<const std::vector<std::uint8_t>> held;
    {
        const std::lock_guard lock(held_mutex);
        if (const auto found = held_shaders.find(key); found != held_shaders.end())
            held = found->second.lock();
    }
    if (!held || std::memcmp(held->data(), bytes, code.BytecodeLength)) {
        held =
            std::make_shared<const std::vector<std::uint8_t>>(bytes, bytes + code.BytecodeLength);
        const std::lock_guard lock(held_mutex);
        held_shaders[key] = held;
    }
    pipeline.shaders.push_back(held);
    return {held->data(), held->size()};
}
void hold_signature(DeferredPipeline &pipeline, ID3D12RootSignature *signature) {
    if (!signature)
        return;
    signature->AddRef();
    pipeline.signatures.push_back(signature);
}
D3D12_INPUT_LAYOUT_DESC hold_layout(DeferredPipeline &pipeline,
                                    const D3D12_INPUT_LAYOUT_DESC &layout) {
    if (!layout.pInputElementDescs || !layout.NumElements)
        return {};
    for (UINT i = 0; i < layout.NumElements; ++i) {
        auto element = layout.pInputElementDescs[i];
        if (element.SemanticName)
            element.SemanticName = pipeline.names.emplace_back(element.SemanticName).c_str();
        pipeline.elements.push_back(element);
    }
    return {pipeline.elements.data(), layout.NumElements};
}
void let_go(DeferredPipeline &pipeline) {
    for (auto *const signature : pipeline.signatures)
        signature->Release();
    pipeline.signatures.clear();
    pipeline.shaders.clear();
}
ID3D12PipelineState *made_pipeline(DeferredPipeline &pipeline) {
    std::call_once(pipeline.once, [&] {
        void *made = nullptr;
        const auto iid = __uuidof(ID3D12PipelineState);
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{pipeline.stream.size(),
                                                      pipeline.stream.data()};
        const auto result =
            pipeline.kind == 0
                ? create_graphics_pipeline(pipeline.device, &pipeline.graphics, iid, &made)
            : pipeline.kind == 1
                ? (bvh_pipeline = pipeline.bvh,
                   create_compute_pipeline(pipeline.device, &pipeline.compute, iid, &made))
                : create_pipeline_state(pipeline.device, &stream, iid, &made);
        bvh_pipeline = false;
        pipeline.host = SUCCEEDED(result) ? static_cast<ID3D12PipelineState *>(made) : nullptr;
        if (pipeline.host && !pipeline.name.empty())
            pipeline.host->SetName(pipeline.name.c_str());
        if (pipeline.host && dred_marks()) {
            const std::lock_guard lock(kept_mutex);
            pipeline_marks[pipeline.host] += pipeline.name;
        }
        if (static std::atomic<int> told{0}; !pipeline.host && told++ < 8) {
            std::fprintf(stderr,
                         "[Runtime] a pipeline the title made earlier is turned down by the host "
                         "when a list is first given it (0x%08lx): what is drawn or computed "
                         "with it is left out\n",
                         static_cast<unsigned long>(result));
            std::fflush(stderr);
        }
        let_go(pipeline);
    });
    pipeline.ready.store(true, std::memory_order_release);
    return pipeline.host;
}
ID3D12PipelineState *host_pipeline(ID3D12PipelineState *state) {
    auto *const deferred = deferred_of(state);
    return deferred ? made_pipeline(*deferred) : state;
}
HRESULT STDMETHODCALLTYPE deferred_query(void *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    *object = nullptr;
    if (!is_any<IUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12PipelineState>(
            iid))
        return E_NOINTERFACE;
    ++static_cast<DeferredPipeline *>(self)->references;
    *object = self;
    return S_OK;
}
ULONG STDMETHODCALLTYPE deferred_add_ref(void *self) {
    return ++static_cast<DeferredPipeline *>(self)->references;
}
ULONG STDMETHODCALLTYPE deferred_release(void *self) {
    auto *const pipeline = static_cast<DeferredPipeline *>(self);
    const auto left = --pipeline->references;
    if (left == 0) {
        let_go(*pipeline);
        if (pipeline->host)
            pipeline->host->Release();
        delete pipeline;
    }
    return left;
}
std::mutex making_mutex;
std::condition_variable to_make_added, pipeline_made;
std::deque<DeferredPipeline *> to_make_compute, to_make,
    to_make_heavy; // each with a reference of ours
void make_pipelines() {
    for (;;) {
        DeferredPipeline *pipeline = nullptr;
        {
            std::unique_lock lock(making_mutex);
            to_make_added.wait(lock, [] {
                return !to_make_compute.empty() || !to_make.empty() || !to_make_heavy.empty();
            });
            auto &queue = !to_make_compute.empty() ? to_make_compute
                          : !to_make.empty()       ? to_make
                                                   : to_make_heavy;
            if (&queue == &to_make_compute) {
                const auto best = std::min_element(
                    queue.begin(), queue.end(),
                    [](const DeferredPipeline *a, const DeferredPipeline *b) {
                        return a->compute.CS.BytecodeLength < b->compute.CS.BytecodeLength;
                    });
                pipeline = *best;
                queue.erase(best);
            } else {
                pipeline = queue.front();
                queue.pop_front();
            }
        }
        const auto started = std::chrono::steady_clock::now();
        made_pipeline(*pipeline);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        if (ms > 3000.0) {
            std::fprintf(
                stderr, "[Runtime] slow pipeline: kind %d cs=%zu %.0f ms\n", pipeline->kind,
                pipeline->kind == 1 ? pipeline->compute.CS.BytecodeLength : std::size_t{0}, ms);
            std::fflush(stderr);
        }
        // taken, so that a list that has just found it not made is waiting when told
        { const std::lock_guard lock(making_mutex); }
        pipeline_made.notify_all();
        deferred_release(pipeline);
    }
}
ID3D12PipelineState *list_pipeline(ID3D12PipelineState *state) {
    auto *const deferred = deferred_of(state);
    if (!deferred)
        return state;
    if (deferred->ready.load(std::memory_order_acquire))
        return deferred->host;
    // One thread, or XV_PSO_THREADS: the host's driver takes much memory over a pipeline, and
    // with a title that takes most of the machine's, two or four at once each took a minute
    // where one alone takes a third of a second (the system's memory paged out). The host's
    // driver's blobs, kept (with_driver_blob), make the next run's quick instead.
    static const bool started = [] {
        unsigned threads = 2;
        if (const auto *const text = std::getenv("XV_PSO_THREADS"); text && std::atoi(text) > 0)
            threads = static_cast<unsigned>(std::atoi(text));
        for (unsigned n = 0; n < threads; ++n) {
            HANDLE th = CreateThread(
                nullptr, 16ull << 20,
                [](LPVOID) -> DWORD {
                    make_pipelines();
                    return 0;
                },
                nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
            if (th)
                CloseHandle(th);
            else
                std::thread(make_pipelines).detach();
        }
        return true;
    }();
    static_cast<void>(started);
    using Clock = std::chrono::steady_clock;
    static std::uint64_t frame = ~0ull;
    static Clock::duration left_graphics{}, left_compute{};
    if (!deferred->queued.load())
        record_pipeline(*deferred);
    const bool is_compute = deferred->kind == 1;
    const bool is_heavy = is_compute && deferred->compute.CS.BytecodeLength > 32768;
    std::unique_lock lock(making_mutex);
    if (!deferred->queued.exchange(true)) {
        deferred_add_ref(deferred);
        (is_heavy ? to_make_heavy : is_compute ? to_make_compute : to_make).push_back(deferred);
        to_make_added.notify_one();
    }
    if (is_heavy)
        return nullptr;
    static const auto budget = [] {
        if (const auto *const text = std::getenv("XV_PIPELINE_WAIT_MS");
            text && std::atoi(text) > 0)
            return std::chrono::milliseconds(std::atoi(text));
        return std::chrono::milliseconds(1000);
    }();
    static const auto compute_budget = std::max(budget, std::chrono::milliseconds(1500));
    if (const auto now = frames_shown(); now != frame) {
        frame = now;
        left_graphics = budget;
        left_compute = compute_budget;
    }
    auto &left = is_compute ? left_compute : left_graphics;
    const auto waited_from = Clock::now();
    pipeline_made.wait_for(lock, left, [&] { return deferred->ready.load(); });
    left -= std::min(left, Clock::now() - waited_from);
    if (deferred->ready.load(std::memory_order_acquire))
        return deferred->host;
    if (static std::atomic<bool> told{false}; !told.exchange(true)) {
        std::fprintf(stderr, "[Runtime] a pipeline the host's driver takes long to make is left "
                             "out of the frame until it is made\n");
        std::fflush(stderr);
    }
    return nullptr;
}
HRESULT STDMETHODCALLTYPE deferred_get_data(void *, REFGUID, UINT *size, void *) {
    if (size)
        *size = 0;
    return DXGI_ERROR_NOT_FOUND;
}
HRESULT STDMETHODCALLTYPE deferred_set_data(void *, REFGUID, UINT, const void *) { return S_OK; }
HRESULT STDMETHODCALLTYPE deferred_set_name(void *self, const wchar_t *name) {
    auto *const pipeline = static_cast<DeferredPipeline *>(self);
    pipeline->name = name ? name : L"";
    if (pipeline->host)
        pipeline->host->SetName(pipeline->name.c_str());
    return S_OK;
}
HRESULT STDMETHODCALLTYPE deferred_get_device(void *self, REFIID iid, void **device) {
    return static_cast<DeferredPipeline *>(self)->device->QueryInterface(iid, device);
}
HRESULT STDMETHODCALLTYPE deferred_cached_blob(void *self, ID3DBlob **blob) {
    auto *const host = made_pipeline(*static_cast<DeferredPipeline *>(self));
    return host ? host->GetCachedBlob(blob) : E_FAIL;
}
template <std::size_t Index> HRESULT STDMETHODCALLTYPE unknown_deferred_method(void *) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] unimplemented Direct3D 12 call: pipeline slot %zu from %s\n", Index,
                     detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    return E_NOTIMPL;
}
template <std::size_t... Index>
std::array<Slot, 24> deferred_vtable_of(std::index_sequence<Index...>) {
    std::array<Slot, 24> vtable{reinterpret_cast<Slot>(&unknown_deferred_method<Index>)...};
    vtable[0] = reinterpret_cast<Slot>(&deferred_query);
    vtable[1] = reinterpret_cast<Slot>(&deferred_add_ref);
    vtable[2] = reinterpret_cast<Slot>(&deferred_release);
    vtable[3] = reinterpret_cast<Slot>(&deferred_get_data);
    vtable[4] = vtable[5] = reinterpret_cast<Slot>(&deferred_set_data);
    vtable[6] = reinterpret_cast<Slot>(&deferred_set_name);
    vtable[7] = reinterpret_cast<Slot>(&deferred_get_device);
    vtable[8] = reinterpret_cast<Slot>(&deferred_cached_blob);
    return vtable;
}
std::array<Slot, 24> deferred_vtable = deferred_vtable_of(std::make_index_sequence<24>{});
DeferredPipeline *deferred_of(const void *pipeline) {
    return pipeline && *static_cast<Slot *const *>(pipeline) == deferred_vtable.data()
               ? static_cast<DeferredPipeline *>(const_cast<void *>(pipeline))
               : nullptr;
}
HRESULT hand_out_deferred(std::unique_ptr<DeferredPipeline> pipeline, REFIID iid, void **state) {
    pipeline->vtable = deferred_vtable.data();
    auto *const made = pipeline.release();
    const auto result = deferred_query(made, iid, state);
    deferred_release(made);
    return result;
}
HRESULT wrap_ready_pipeline(ID3D12Device *self, ID3D12PipelineState *host, REFIID iid,
                            void **state) {
    if (!deferrable(iid)) {
        *state = host;
        return S_OK;
    }
    auto wrapped = std::make_unique<DeferredPipeline>();
    wrapped->device = self;
    wrapped->host = host;
    wrapped->ready.store(true, std::memory_order_release);
    // there is nothing left to make: made_pipeline would make one from the empty
    // description, be turned down, and put nothing in the place of `host`
    std::call_once(wrapped->once, [] {});
    return hand_out_deferred(std::move(wrapped), iid, state);
}
HRESULT STDMETHODCALLTYPE deferred_graphics_pipeline(ID3D12Device *self,
                                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                     REFIID iid, void **state) {
    if (!desc || !state || !deferrable(iid) || desc->StreamOutput.NumEntries ||
        desc->CachedPSO.pCachedBlob)
        return create_graphics_pipeline(self, desc, iid, state);
    auto pipeline = std::make_unique<DeferredPipeline>();
    pipeline->device = self;
    auto &kept = pipeline->graphics;
    kept = *desc;
    for (auto *const shader : {&kept.VS, &kept.PS, &kept.DS, &kept.HS, &kept.GS})
        *shader = hold_shader(*pipeline, *shader);
    kept.StreamOutput = {};
    kept.InputLayout = hold_layout(*pipeline, desc->InputLayout);
    hold_signature(*pipeline, desc->pRootSignature);
    return hand_out_deferred(std::move(pipeline), iid, state);
}
HRESULT STDMETHODCALLTYPE deferred_compute_pipeline(ID3D12Device *self,
                                                    const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                    REFIID iid, void **state) {
    const bool builder = from_bvh_builder(_ReturnAddress());
    if (!desc || !state || !deferrable(iid) || desc->CachedPSO.pCachedBlob) {
        bvh_pipeline = builder;
        const auto result = create_compute_pipeline(self, desc, iid, state);
        bvh_pipeline = false;
        return result;
    }
    auto pipeline = std::make_unique<DeferredPipeline>();
    pipeline->device = self;
    pipeline->kind = 1;
    pipeline->bvh = builder;
    pipeline->compute = *desc;
    pipeline->compute.CS = hold_shader(*pipeline, desc->CS);
    hold_signature(*pipeline, desc->pRootSignature);
    return hand_out_deferred(std::move(pipeline), iid, state);
}
HRESULT STDMETHODCALLTYPE deferred_pipeline_state(ID3D12Device *self,
                                                  const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                                                  REFIID iid, void **state) {
    if (!desc || !state || !deferrable(iid) || !desc->pPipelineStateSubobjectStream)
        return create_pipeline_state(self, desc, iid, state);
    auto pipeline = std::make_unique<DeferredPipeline>();
    pipeline->device = self;
    pipeline->kind = 2;
    const auto *const bytes =
        static_cast<const std::uint8_t *>(desc->pPipelineStateSubobjectStream);
    auto &stream = pipeline->stream;
    stream.assign(bytes, bytes + desc->SizeInBytes);
    // what each subobject points to, copied: shaders (amplification and mesh at the Series
    // kit's 23 and 24), the root signature and the input layout
    for (std::size_t at = 0; at + 8 <= stream.size();) {
        std::uint32_t type;
        std::memcpy(&type, stream.data() + at, 4);
        if (type >= std::size(subobject_sizes) || at + subobject_sizes[type] > stream.size())
            return create_pipeline_state(self, desc, iid, state);
        auto *const value = stream.data() + at + 8;
        if ((type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
             type <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
            type == 23 || type == 24) {
            D3D12_SHADER_BYTECODE code;
            std::memcpy(&code, value, sizeof code);
            code = hold_shader(*pipeline, code);
            std::memcpy(value, &code, sizeof code);
        } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
            ID3D12RootSignature *signature;
            std::memcpy(&signature, value, sizeof signature);
            hold_signature(*pipeline, signature);
        } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
            D3D12_INPUT_LAYOUT_DESC layout;
            std::memcpy(&layout, value, sizeof layout);
            layout = hold_layout(*pipeline, layout);
            std::memcpy(value, &layout, sizeof layout);
        } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT ||
                   type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO ||
                   type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) {
            // what is not copied here: the declarations, the blob or the views' places, the
            // first of each a pointer to them or (view instancing) how many there are
            std::uint64_t first;
            std::memcpy(&first, value, sizeof first);
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING)
                first &= 0xffffffffu;
            if (first)
                return create_pipeline_state(self, desc, iid, state);
        }
        at += subobject_sizes[type];
    }
    return hand_out_deferred(std::move(pipeline), iid, state);
}
std::filesystem::path recipe_folder() {
    const auto &folder = shader_cache_directory();
    return folder.empty() ? folder : folder / "pipelines";
}
template <class T> void put_number(T &field, std::uint64_t number) {
    std::memcpy(&field, &number, sizeof number);
}
void record_pipeline(const DeferredPipeline &pipeline) {
    static const auto folder = recipe_folder();
    static const bool off = [] {
        const auto *const text = std::getenv("XV_PSO_RECIPES");
        return text && *text == '0';
    }();
    if (folder.empty() || pipeline.bvh || off)
        return;
    Recipe recipe;
    if (pipeline.kind == 0) {
        auto desc = pipeline.graphics;
        put_number(desc.pRootSignature, recipe.signature(desc.pRootSignature));
        for (auto *const shader : {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS})
            put_number(shader->pShaderBytecode, recipe.shader(*shader));
        put_number(desc.InputLayout.pInputElementDescs, recipe.layout(desc.InputLayout));
        desc.CachedPSO = {};
        const auto *const raw = reinterpret_cast<const std::uint8_t *>(&desc);
        recipe.desc.assign(raw, raw + sizeof desc);
    } else if (pipeline.kind == 1) {
        auto desc = pipeline.compute;
        put_number(desc.pRootSignature, recipe.signature(desc.pRootSignature));
        put_number(desc.CS.pShaderBytecode, recipe.shader(desc.CS));
        desc.CachedPSO = {};
        const auto *const raw = reinterpret_cast<const std::uint8_t *>(&desc);
        recipe.desc.assign(raw, raw + sizeof desc);
    } else {
        recipe.desc = pipeline.stream;
        for (std::size_t at = 0; at + 8 <= recipe.desc.size();) {
            std::uint32_t type;
            std::memcpy(&type, recipe.desc.data() + at, 4);
            if (type >= std::size(subobject_sizes))
                return;
            auto *const value = recipe.desc.data() + at + 8;
            if ((type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                 type <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
                type == 23 || type == 24) {
                D3D12_SHADER_BYTECODE code;
                std::memcpy(&code, value, sizeof code);
                put_number(code.pShaderBytecode, recipe.shader(code));
                std::memcpy(value, &code, sizeof code);
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                void *signature;
                std::memcpy(&signature, value, sizeof signature);
                put_number(signature, recipe.signature(signature));
                std::memcpy(value, &signature, sizeof signature);
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                D3D12_INPUT_LAYOUT_DESC layout;
                std::memcpy(&layout, value, sizeof layout);
                put_number(layout.pInputElementDescs, recipe.layout(layout));
                std::memcpy(value, &layout, sizeof layout);
            }
            at += subobject_sizes[type];
        }
    }
    if (!recipe.complete)
        return;
    std::vector<std::uint8_t> file(recipe_magic, recipe_magic + 4);
    const auto put = [&](const void *bytes, std::size_t size) {
        file.insert(file.end(), static_cast<const std::uint8_t *>(bytes),
                    static_cast<const std::uint8_t *>(bytes) + size);
    };
    const std::uint32_t head[] = {1, static_cast<std::uint32_t>(pipeline.kind),
                                  static_cast<std::uint32_t>(recipe.parts.size())};
    put(head, sizeof head);
    for (const auto &[type, bytes] : recipe.parts) {
        const std::uint64_t size = bytes.size();
        put(&type, 1);
        put(&size, sizeof size);
        put(bytes.data(), bytes.size());
    }
    const std::uint64_t size = recipe.desc.size();
    put(&size, sizeof size);
    put(recipe.desc.data(), recipe.desc.size());
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.xvpr",
                  static_cast<unsigned long long>(bytes_key(file.data(), file.size())));
    std::error_code error;
    const auto path = folder / name;
    if (std::filesystem::exists(path, error))
        return;
    std::filesystem::create_directories(folder, error);
    auto part = path;
    part += ".part";
    if (std::ofstream out(part, std::ios::binary); out) {
        out.write(reinterpret_cast<const char *>(file.data()),
                  static_cast<std::streamsize>(file.size()));
        out.close();
        std::filesystem::rename(part, path, error);
    }
}
bool warm_pipeline(ID3D12Device *device, const std::vector<std::uint8_t> &file) {
    std::size_t at = 0;
    const auto take = [&](void *to, std::size_t size) {
        if (at + size > file.size())
            return false;
        std::memcpy(to, file.data() + at, size);
        at += size;
        return true;
    };
    char magic[4];
    std::uint32_t head[3];
    if (!take(magic, 4) || std::memcmp(magic, recipe_magic, 4) || !take(head, sizeof head) ||
        head[0] != 1)
        return false;
    struct Part {
        std::uint8_t type;
        std::vector<std::uint8_t> bytes;
        ID3D12RootSignature *signature = nullptr;
        std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    };
    std::vector<Part> parts(head[2]);
    bool fine = true;
    for (auto &part : parts) {
        std::uint64_t size = 0;
        if (!take(&part.type, 1) || !take(&size, sizeof size) || at + size > file.size())
            return false;
        part.bytes.assign(file.begin() + at, file.begin() + at + size);
        at += size;
        if (part.type == 1)
            fine &= SUCCEEDED(create_root_signature(device, 0, part.bytes.data(), part.bytes.size(),
                                                    IID_PPV_ARGS(&part.signature)));
        if (part.type == 3 && part.bytes.size() >= 4) {
            std::uint32_t count = 0;
            std::memcpy(&count, part.bytes.data(), 4);
            for (std::size_t from = 4; part.elements.size() < count && from < part.bytes.size();) {
                const auto *const name = reinterpret_cast<const char *>(part.bytes.data() + from);
                from += std::strlen(name) + 1;
                D3D12_INPUT_ELEMENT_DESC element{};
                if (from + sizeof element > part.bytes.size())
                    break;
                std::memcpy(&element, part.bytes.data() + from, sizeof element);
                element.SemanticName = name;
                from += sizeof element;
                part.elements.push_back(element);
            }
        }
    }
    std::uint64_t size = 0;
    std::vector<std::uint8_t> desc;
    if (!take(&size, sizeof size) || at + size > file.size())
        return false;
    desc.assign(file.begin() + at, file.begin() + at + size);
    const auto part_of = [&](const void *number) -> Part * {
        const auto index = reinterpret_cast<std::uintptr_t>(number);
        return index && index <= parts.size() ? &parts[index - 1] : nullptr;
    };
    const auto signature = [&](void *number) -> ID3D12RootSignature * {
        auto *const part = part_of(number);
        return part ? part->signature : nullptr;
    };
    const auto shader = [&](D3D12_SHADER_BYTECODE &code) {
        auto *const part = part_of(code.pShaderBytecode);
        code = part ? D3D12_SHADER_BYTECODE{part->bytes.data(), part->bytes.size()}
                    : D3D12_SHADER_BYTECODE{};
    };
    const auto layout = [&](D3D12_INPUT_LAYOUT_DESC &layout) {
        auto *const part = part_of(layout.pInputElementDescs);
        layout = part ? D3D12_INPUT_LAYOUT_DESC{part->elements.data(),
                                                static_cast<UINT>(part->elements.size())}
                      : D3D12_INPUT_LAYOUT_DESC{};
    };
    void *made = nullptr;
    if (fine && head[1] == 0 && desc.size() == sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics;
        std::memcpy(&graphics, desc.data(), sizeof graphics);
        graphics.pRootSignature = signature(graphics.pRootSignature);
        for (auto *const code :
             {&graphics.VS, &graphics.PS, &graphics.DS, &graphics.HS, &graphics.GS})
            shader(*code);
        layout(graphics.InputLayout);
        create_graphics_pipeline(device, &graphics,
                                 IID_PPV_ARGS(reinterpret_cast<ID3D12PipelineState **>(&made)));
    } else if (fine && head[1] == 1 && desc.size() == sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute;
        std::memcpy(&compute, desc.data(), sizeof compute);
        compute.pRootSignature = signature(compute.pRootSignature);
        shader(compute.CS);
        create_compute_pipeline(device, &compute,
                                IID_PPV_ARGS(reinterpret_cast<ID3D12PipelineState **>(&made)));
    } else if (fine && head[1] == 2) {
        for (std::size_t at_object = 0; at_object + 8 <= desc.size();) {
            std::uint32_t type;
            std::memcpy(&type, desc.data() + at_object, 4);
            if (type >= std::size(subobject_sizes))
                break;
            auto *const value = desc.data() + at_object + 8;
            if ((type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                 type <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
                type == 23 || type == 24) {
                D3D12_SHADER_BYTECODE code;
                std::memcpy(&code, value, sizeof code);
                shader(code);
                std::memcpy(value, &code, sizeof code);
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                void *number;
                std::memcpy(&number, value, sizeof number);
                void *made_signature = signature(number);
                std::memcpy(value, &made_signature, sizeof made_signature);
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                D3D12_INPUT_LAYOUT_DESC elements;
                std::memcpy(&elements, value, sizeof elements);
                layout(elements);
                std::memcpy(value, &elements, sizeof elements);
            }
            at_object += subobject_sizes[type];
        }
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{desc.size(), desc.data()};
        create_pipeline_state(device, &stream,
                              IID_PPV_ARGS(reinterpret_cast<ID3D12PipelineState **>(&made)));
    }
    if (made)
        static_cast<IUnknown *>(made)->Release();
    for (auto &part : parts)
        if (part.signature)
            part.signature->Release();
    return true;
}
} // namespace impl

using namespace impl;
std::size_t warm_pipelines(unsigned threads) {
    const auto folder = recipe_folder();
    std::error_code error;
    if (folder.empty() || !std::filesystem::is_directory(folder, error))
        return 0;
    console = Target::scarlett;
    ID3D12Device *device = nullptr;
    if (FAILED(xbox_create_device(nullptr, nullptr, IID_PPV_ARGS(&device))))
        return 0;
    std::set<std::string> done;
    const auto done_file = folder / "done.txt";
    for (std::ifstream in(done_file); in;) {
        std::string line;
        if (std::getline(in, line) && !line.empty())
            done.insert(line);
    }
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error))
        if (entry.path().extension() == ".xvpr" && !done.contains(entry.path().filename().string()))
            files.push_back(entry.path());
    std::atomic<std::size_t> next{0}, made{0};
    std::mutex done_mutex;
    std::ofstream done_out(done_file, std::ios::app);
    const auto work = [&] {
        for (std::size_t index; (index = next++) < files.size();) {
            std::ifstream in(files[index], std::ios::binary);
            const std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), {});
            if (!warm_pipeline(device, file))
                continue;
            const std::lock_guard lock(done_mutex);
            done_out << files[index].filename().string() << '\n' << std::flush;
            if (++made % 25 == 0)
                std::fprintf(stderr,
                             "[Runtime] pipelines made: %zu of %zu, driver blobs kept %llu\n",
                             made.load(), files.size(),
                             static_cast<unsigned long long>(driver_blobs.kept.load()));
        }
    };
    std::vector<HANDLE> workers;
    for (unsigned n = 1; n < std::max(threads, 1u); ++n) {
        HANDLE th = CreateThread(
            nullptr, 16ull << 20,
            [](LPVOID ctx) -> DWORD {
                (*static_cast<const decltype(work) *>(ctx))();
                return 0;
            },
            const_cast<void *>(static_cast<const void *>(&work)), STACK_SIZE_PARAM_IS_A_RESERVATION,
            nullptr);
        if (th)
            workers.push_back(th);
    }
    work();
    for (HANDLE th : workers) {
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
    }
    flush_pipeline_library();
    device->Release();
    return made;
}
namespace impl {
template <std::size_t... Index>
std::array<Slot, sizeof...(Index)> later_device_methods(std::index_sequence<Index...>) {
    return {reinterpret_cast<Slot>(&moved_method<host_device_slots + Index>)...};
}
HRESULT WINAPI xbox_create_device(void *, const UINT *parameters, REFIID iid, void **device) {
    if (!device)
        return E_POINTER;
    *device = nullptr;
    // the first of the parameters is the version of the kit the title was built with
    if (parameters && console == Target::scarlett) {
        std::fprintf(stderr, "[Runtime] the title asks for Direct3D 12 of kit version 0x%x\n",
                     *parameters);
    }
    configure_lists();
    using Create = HRESULT(WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    bool use_vulkan = graphics::effective_backend() == graphics::Backend::vulkan &&
                      vulkan_d3d12_modules().d3d12 != nullptr;
    // XV_D3D_DRED: what the GPU was doing when the host drops the device, without the debug
    // layer, which runs the queues one after the other and so hides what they do at once
    if (!use_vulkan && (std::getenv("XV_D3D_DEBUG") || std::getenv("XV_D3D_DRED"))) {
        using GetDebug = HRESULT(WINAPI *)(REFIID, void **);
        const auto get_debug = host_d3d12_from<GetDebug>("D3D12GetDebugInterface", false);
        if (ID3D12Debug *debug = nullptr; std::getenv("XV_D3D_DEBUG") && get_debug &&
                                          SUCCEEDED(get_debug(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            // XV_D3D_DEBUG=2: also what each draw reads, checked on the GPU (slow)
            if (ID3D12Debug1 *gpu = nullptr; std::atoi(std::getenv("XV_D3D_DEBUG")) >= 2 &&
                                             SUCCEEDED(debug->QueryInterface(IID_PPV_ARGS(&gpu)))) {
                // 3: the queues not serialized, as they are without the debug layer
                if (std::atoi(std::getenv("XV_D3D_DEBUG")) == 3)
                    gpu->SetEnableSynchronizedCommandQueueValidation(FALSE);
                else
                    gpu->SetEnableGPUBasedValidation(TRUE);
                gpu->Release();
            }
            debug->Release();
        }
        // The debug layer raises an exception of its own (0x87d) for some messages, for a
        // debugger to see. With none attached and a title's frames below, nobody takes it
        // and the process ends: it is passed over.
        static const auto passed_over =
            AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS *exception) -> LONG {
                return exception->ExceptionRecord->ExceptionCode == 0x87d
                           ? EXCEPTION_CONTINUE_EXECUTION
                           : EXCEPTION_CONTINUE_SEARCH;
            });
        static_cast<void>(passed_over);
        // what the GPU was doing when the device goes, and where it faulted
        if (ID3D12DeviceRemovedExtendedDataSettings *dred = nullptr;
            get_debug && SUCCEEDED(get_debug(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->Release();
        }
    }

    const auto make_host_device = [&](bool via_vulkan, ID3D12Device *&out_host) -> HRESULT {
        const auto create = host_d3d12_from<Create>("D3D12CreateDevice", via_vulkan);
        if (!create)
            return E_NOTIMPL;
        HRESULT hr = E_NOTIMPL;
        IDXGIFactory6 *factory = nullptr;
        IDXGIAdapter1 *chosen = nullptr;
        int best_score = -1;
        if (SUCCEEDED(create_dxgi_factory_for(via_vulkan, 0, IID_PPV_ARGS(&factory))) && factory) {
            if (!via_vulkan && std::getenv("XV_D3D_WARP") && *std::getenv("XV_D3D_WARP") &&
                *std::getenv("XV_D3D_WARP") != '0') {
                factory->EnumWarpAdapter(IID_PPV_ARGS(&chosen));
            } else {
                IDXGIAdapter1 *candidate = nullptr;
                for (UINT idx = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(
                         idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)));
                     ++idx, candidate = nullptr) {
                    DXGI_ADAPTER_DESC1 desc{};
                    candidate->GetDesc1(&desc);
                    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                        candidate->Release();
                        continue;
                    }
                    ID3D12Device *probe = nullptr;
                    if (FAILED(create(candidate, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&probe))) ||
                        !probe) {
                        candidate->Release();
                        continue;
                    }
                    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
                    const bool sm66 = SUCCEEDED(probe->CheckFeatureSupport(
                                          D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) &&
                                      sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
                    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
                    const bool mesh = SUCCEEDED(probe->CheckFeatureSupport(
                                          D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof opt7)) &&
                                      opt7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
                    probe->Release();
                    const int score = (mesh ? 4 : 0) + (sm66 ? 2 : 0) + (idx == 0 ? 1 : 0);
                    if (score > best_score) {
                        if (chosen)
                            chosen->Release();
                        chosen = candidate;
                        best_score = score;
                        if (mesh && sm66)
                            break;
                    } else {
                        candidate->Release();
                    }
                }
            }
            factory->Release();
        }
        if (chosen) {
            DXGI_ADAPTER_DESC1 desc{};
            chosen->GetDesc1(&desc);
            hr = create(chosen, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&out_host));
            if (SUCCEEDED(hr) && out_host) {
                D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
                out_host->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm);
                D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
                out_host->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof opt7);
                std::fprintf(stderr,
                             "[Runtime] %s adapter: %ls (%llu MiB VRAM, SM %u.%u, mesh "
                             "tier %u)\n",
                             via_vulkan ? "Vulkan (D3D12)" : "Direct3D 12", desc.Description,
                             static_cast<unsigned long long>(desc.DedicatedVideoMemory >> 20),
                             (static_cast<unsigned>(sm.HighestShaderModel) >> 4) & 0xf,
                             static_cast<unsigned>(sm.HighestShaderModel) & 0xf,
                             static_cast<unsigned>(opt7.MeshShaderTier));
            }
            chosen->Release();
        }
        if (FAILED(hr))
            hr = create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&out_host));
        return hr;
    };

    ID3D12Device *host = nullptr;
    HRESULT result = make_host_device(use_vulkan, host);
    if (use_vulkan && FAILED(result)) {
        std::fprintf(
            stderr, "[Runtime] Vulkan D3D12 device failed (0x%08lx), falling back to Direct3D 12\n",
            static_cast<unsigned long>(result));
        use_vulkan = false;
        result = make_host_device(false, host);
    }
    active_d3d12_vulkan = use_vulkan && SUCCEEDED(result);
    if (SUCCEEDED(result)) {
        d3d12_device = host;
        graphics::drawing_with(use_vulkan ? "Vulkan" : "Direct3D 12");
    }
    if (ID3D12InfoQueue *queue = nullptr;
        SUCCEEDED(result) && SUCCEEDED(host->QueryInterface(IID_PPV_ARGS(&queue))))
        debug_messages = queue;
    std::fprintf(stderr, "[Runtime] %s device for an %s title on the host: 0x%08lx\n",
                 use_vulkan ? "Vulkan D3D12" : "Direct3D 12",
                 std::string(target_name(console)).c_str(), static_cast<unsigned long>(result));
    // which runtime the host's d3d12.dll took: the system's, or the newer one next to xvboot
    if (wchar_t path[MAX_PATH];
        SUCCEEDED(result) &&
        GetModuleFileNameW(GetModuleHandleW(L"D3D12Core.dll"), path, MAX_PATH)) {
        ID3D12Device *later = nullptr;
        static constexpr GUID device10{
            0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}};
        const bool has =
            SUCCEEDED(host->QueryInterface(device10, reinterpret_cast<void **>(&later)));
        if (later)
            later->Release();
        std::fprintf(stderr,
                     "[Runtime] the host's Direct3D 12 runtime is %ls (%s ID3D12Device10)\n", path,
                     has ? "with" : "without");
    }
    std::fflush(stderr);
    if (FAILED(result))
        return result;
    auto overrides =
        unknown_device_methods(std::make_index_sequence<device_slots - host_device_slots>{});
    overrides.push_back({0, reinterpret_cast<Slot>(&device_query)});
    overrides.push_back({13, reinterpret_cast<Slot>(&check_feature_support)});
    overrides.push_back({14, reinterpret_cast<Slot>(&create_descriptor_heap)});
    overrides.push_back({15, reinterpret_cast<Slot>(&descriptor_increment)});
    overrides.push_back({16, reinterpret_cast<Slot>(&create_root_signature)});
    overrides.push_back({41, reinterpret_cast<Slot>(&create_command_signature)});
    overrides.push_back({38, reinterpret_cast<Slot>(&copyable_footprints)});
    overrides.push_back({37, reinterpret_cast<Slot>(&device_removed_reason)});
    if (console == Target::scarlett)
        overrides.push_back({28, reinterpret_cast<Slot>(&create_heap)});
    overrides.push_back({17, reinterpret_cast<Slot>(&create_cbv)});
    overrides.push_back({18, reinterpret_cast<Slot>(&create_srv)});
    overrides.push_back({19, reinterpret_cast<Slot>(&create_uav)});
    overrides.push_back({20, reinterpret_cast<Slot>(&create_target_view<20>)});
    overrides.push_back({21, reinterpret_cast<Slot>(&create_target_view<21>)});
    overrides.push_back({22, reinterpret_cast<Slot>(&create_sampler)});
    if (console == Target::scarlett)
        overrides.push_back({61, reinterpret_cast<Slot>(&create_sampler_x)});
    overrides.push_back({55, reinterpret_cast<Slot>(&create_derived_graphics_pipeline)});
    overrides.push_back({23, reinterpret_cast<Slot>(&copy_descriptors)});
    overrides.push_back({24, reinterpret_cast<Slot>(&copy_descriptors_simple)});
    overrides.push_back({25, reinterpret_cast<Slot>(&resource_allocation_info)});
    // GetAdapterLuid returns its 8 bytes in RAX
    overrides.push_back({43, reinterpret_cast<Slot>(&returned_in_rax<43>)});
    overrides.push_back({26, reinterpret_cast<Slot>(&custom_heap_properties)});
    overrides.push_back({27, reinterpret_cast<Slot>(&create_committed_resource)});
    overrides.push_back({44, reinterpret_cast<Slot>(&create_placed_resource_x)});
    if (console == Target::scarlett)
        overrides.push_back({133, reinterpret_cast<Slot>(&create_placed_resource_x_layout)});
    if (console == Target::scarlett) {
        overrides.push_back({127, reinterpret_cast<Slot>(&create_committed_resource_layout)});
        overrides.push_back({70, reinterpret_cast<Slot>(&create_srv_at)});
        overrides.push_back({57, reinterpret_cast<Slot>(&deserialize_pipeline<0>)});
        overrides.push_back({67, reinterpret_cast<Slot>(&deserialize_pipeline<1>)});
        overrides.push_back({71, reinterpret_cast<Slot>(&create_uav_at)});
        overrides.push_back({76, reinterpret_cast<Slot>(&create_committed_resource_x)});
    }
    overrides.push_back({8, reinterpret_cast<Slot>(&create_command_queue)});
    overrides.push_back({62, reinterpret_cast<Slot>(&create_compute_pipeline_x)});
    overrides.push_back({74, reinterpret_cast<Slot>(&register_page_pool)});
    overrides.push_back({10, reinterpret_cast<Slot>(&deferred_graphics_pipeline)});
    overrides.push_back({11, reinterpret_cast<Slot>(&deferred_compute_pipeline)});
    overrides.push_back({48, reinterpret_cast<Slot>(&create_command_queue_x)});
    overrides.push_back({73, reinterpret_cast<Slot>(&create_command_list)});
    overrides.push_back({12, reinterpret_cast<Slot>(&create_command_list_desktop)});
    overrides.push_back({9, reinterpret_cast<Slot>(&create_command_allocator)});
    overrides.push_back({36, reinterpret_cast<Slot>(&create_fence)});
    overrides.push_back({29, reinterpret_cast<Slot>(&create_placed_resource)});
    overrides.push_back({30, reinterpret_cast<Slot>(&create_reserved_resource)});
    overrides.push_back({60, reinterpret_cast<Slot>(&create_graphics_pipeline_x)});
    for (const std::size_t ignored : {49, 50, 51, 52, 53, 54, 58, 69, 72, 75})
        overrides.push_back({ignored, reinterpret_cast<Slot>(&ignored_device_method)});
    overrides.push_back({68, reinterpret_cast<Slot>(&gpu_hardware_configuration)});
    // how a GDK title paces its frames: there is no swap chain to wait for
    overrides.push_back({78, reinterpret_cast<Slot>(&set_frame_interval)});
    overrides.push_back({79, reinterpret_cast<Slot>(&schedule_frame_event)});
    overrides.push_back({80, reinterpret_cast<Slot>(&wait_frame_event)});
    overrides.push_back({81, reinterpret_cast<Slot>(&frame_statistics)});
    // The later device interfaces follow the console's own methods, where the host has them
    // right after the first interface's 44: ID3D12Device1 to 3 on Xbox One (87 to 92), and up
    // to ID3D12Device8 on Xbox Series (83 to 112, with a console method at 104).
    const auto later = later_device_methods(std::make_index_sequence<32>{});
    if (console == Target::durango) {
        for (std::size_t slot = 87; slot <= 92; ++slot)
            overrides.push_back({slot, later[slot - 87]});
        overrides.push_back({90, reinterpret_cast<Slot>(&deferred_pipeline_state)});
        overrides.push_back({46, reinterpret_cast<Slot>(&create_placed_srv)});
        overrides.push_back({47, reinterpret_cast<Slot>(&create_placed_uav)});
        overrides.push_back({59, reinterpret_cast<Slot>(&default_msaa_parameters)});
    } else {
        for (std::size_t slot = 83; slot <= 103; ++slot)
            overrides.push_back({slot, later[slot - 83]});
        for (std::size_t slot = 105; slot <= 112; ++slot)
            overrides.push_back({slot, later[slot - 84]});
        overrides.push_back({86, reinterpret_cast<Slot>(&deferred_pipeline_state)});
        overrides.push_back({90, reinterpret_cast<Slot>(&create_command_list_1)});
        overrides.push_back({108, reinterpret_cast<Slot>(&resource_allocation_info_2)});
        overrides.push_back({109, reinterpret_cast<Slot>(&create_committed_resource_2)});
        overrides.push_back({111, reinterpret_cast<Slot>(&create_feedback_view)});
        overrides.push_back({121, reinterpret_cast<Slot>(&register_page_pool)});
        overrides.push_back({124, reinterpret_cast<Slot>(&create_command_queue_1)});
        overrides.push_back({128, reinterpret_cast<Slot>(&create_placed_resource_2)});
        overrides.push_back({129, reinterpret_cast<Slot>(&create_reserved_resource_2)});
        overrides.push_back({130, reinterpret_cast<Slot>(&create_sampler_2)});
        overrides.push_back({134, reinterpret_cast<Slot>(&create_component_placed_resource_x2)});
        for (const std::size_t ignored : {120, 122, 123, 125, 126, 131, 132, 135, 136, 137, 138})
            overrides.push_back({ignored, reinterpret_cast<Slot>(&ignored_device_method)});
    }
    // all of the host's vtable, which its runtime calls past the desktop's first 44 too
    console_vtable<Family::device>(host, 96, device_slots, overrides);
    // through the console's QueryInterface, which knows the kits' interface IDs
    const auto queried = device_query(host, iid, device);
    host->Release();
    return queried;
}
} // namespace impl

using namespace impl;
void console_d3d12_resource(void *resource) { console_resource(resource); }
HRESULT made_pipeline(void *pipeline) {
    return !pipeline                                                     ? E_POINTER
           : host_pipeline(static_cast<ID3D12PipelineState *>(pipeline)) ? S_OK
                                                                         : E_FAIL;
}
void *console_command_list(ID3D12GraphicsCommandList *host, bool enhanced_barriers) {
    static const bool configured = [] {
        configure_lists();
        return true;
    }();
    static_cast<void>(configured);
    host->AddRef();
    auto *const list = static_cast<ListProxy *>(make_list_proxy(host));
    list->legacy_barriers = !enhanced_barriers;
    return list;
}
void console_command_allocator(void *allocator) {
    console_vtable<Family::allocator>(allocator, 9, 12,
                                      {{9, reinterpret_cast<Slot>(&set_allocator_callback_x)},
                                       {10, reinterpret_cast<Slot>(&ignored_allocator_method)},
                                       {11, reinterpret_cast<Slot>(&ignored_allocator_method)}});
}
void console_fence(void *fence) {
    console_vtable<Family::fence>(fence, 12, 13,
                                  {{2, reinterpret_cast<Slot>(&release_fence)},
                                   {10, reinterpret_cast<Slot>(&signal_fence)},
                                   {12, reinterpret_cast<Slot>(&fence_gpu_address)}});
}
void call_as_title(const void *code, std::size_t size) {
    const std::lock_guard lock(test_code_mutex);
    for (auto &range : test_code)
        if (!range.start.load()) {
            range.start = static_cast<const std::uint8_t *>(code);
            range.end = static_cast<const std::uint8_t *>(code) + size;
            return;
        }
    throw std::length_error("Too many pieces of code call as the title");
}
void stop_calling_as_title(const void *code) {
    const std::lock_guard lock(test_code_mutex);
    for (auto &range : test_code)
        if (range.start.load() == code) {
            range.end = nullptr;
            range.start = nullptr;
        }
}
void forget_layouts() { later_queue = false; }
void report_failure() {
    auto *const device = d3d12_device.load();
    if (!device)
        return;
    {
        const std::lock_guard lock(signature_mutex);
        std::fprintf(stderr,
                     "[Runtime] root signatures %zu; title descriptors read by their tables: SRV "
                     "%llu, UAV %llu, CBV %llu, sampler %llu\n",
                     tables_of.size(), static_cast<unsigned long long>(decoded[0].load()),
                     static_cast<unsigned long long>(decoded[1].load()),
                     static_cast<unsigned long long>(decoded[2].load()),
                     static_cast<unsigned long long>(decoded[3].load()));
    }
    std::fprintf(stderr,
                 "[Runtime] Direct3D 12 device removed: 0x%08lx; descriptor heaps the title "
                 "let go of: %u\n",
                 static_cast<unsigned long>(device->GetDeviceRemovedReason()),
                 shadows_released.load());
    report_messages();
    ID3D12DeviceRemovedExtendedData *dred = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred))))
        return;
    if (D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
        SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault))) {
        std::fprintf(stderr, "[Runtime] GPU page fault at 0x%llx\n",
                     static_cast<unsigned long long>(fault.PageFaultVA));
        // the objects that held that address, alive and just let go of: a list that reads
        // what was freed under it is told from one that reads where nothing ever was
        const auto list = [](const char *what, const D3D12_DRED_ALLOCATION_NODE *node) {
            for (int n = 0; node && n < 8; node = node->pNext, ++n)
                std::fprintf(stderr, "[Runtime] %s there: type %d %ls\n", what,
                             static_cast<int>(node->AllocationType),
                             node->ObjectNameW ? node->ObjectNameW : L"");
        };
        list("alive", fault.pHeadExistingAllocationNode);
        list("let go of", fault.pHeadRecentFreedAllocationNode);
    }
    if (D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
        SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs)))
        for (auto *node = crumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
            const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
            if (done >= node->BreadcrumbCount)
                continue;
            std::fprintf(stderr, "[Runtime] GPU stopped after %u of %u operations:", done,
                         node->BreadcrumbCount);
            for (UINT i = done > 3 ? done - 3 : 0; i < std::min(done + 3, node->BreadcrumbCount);
                 ++i)
                std::fprintf(stderr, " %s%d", i == done ? ">" : "",
                             static_cast<int>(node->pCommandHistory[i]));
            if (dred_marks() && done)
                std::fprintf(stderr, ", with pipeline %ls",
                             marked_pipeline(node->pCommandList, node->pCommandHistory,
                                             node->BreadcrumbCount, done)
                                 .c_str());
            std::fprintf(stderr, "\n");
        }
    dred->Release();
    std::fflush(stderr);
}
ID3D12Resource *last_render_target() { return last_target.load(); }
std::uint64_t draws_into_target(ID3D12Resource *target) {
    const std::lock_guard lock(draw_mutex);
    const auto found = draws_into.find(target);
    return found == draws_into.end() ? 0 : found->second;
}
std::vector<ID3D12Resource *> bound_render_targets() {
    const std::lock_guard lock(target_mutex);
    return bound_targets;
}
bool read_back(ID3D12Resource *resource, std::vector<std::uint8_t> &data, unsigned &pitch,
               unsigned &width, unsigned &height, DXGI_FORMAT &format,
               D3D12_RESOURCE_STATES state) {
    auto *const queue = first_direct_queue.load();
    ID3D12Device *device = nullptr;
    if (!queue || FAILED(resource->GetDevice(IID_PPV_ARGS(&device))))
        return false;
    const auto desc = resource->GetDesc();
    // a multisampled texture cannot be copied to a buffer
    if (desc.SampleDesc.Count > 1) {
        device->Release();
        return false;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buffer_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    bytes,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource *buffer = nullptr;
    ID3D12CommandAllocator *allocator = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;
    ID3D12Fence *fence = nullptr;
    bool done = false;
    if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&buffer))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                            IID_PPV_ARGS(&list))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        const D3D12_TEXTURE_COPY_LOCATION target{
            buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}};
        const D3D12_TEXTURE_COPY_LOCATION source{
            resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
        list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        list->Close();
        ID3D12CommandList *const lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, 1);
        auto *const event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(1, event);
        WaitForSingleObject(event, 5000);
        CloseHandle(event);
        void *mapped = nullptr;
        if (SUCCEEDED(buffer->Map(0, nullptr, &mapped))) {
            const auto *start = static_cast<const std::uint8_t *>(mapped) + footprint.Offset;
            data.assign(start, start + std::size_t{footprint.Footprint.RowPitch} *
                                           footprint.Footprint.Height);
            buffer->Unmap(0, nullptr);
            pitch = footprint.Footprint.RowPitch;
            width = footprint.Footprint.Width;
            height = footprint.Footprint.Height;
            format = desc.Format;
            done = true;
        }
    }
    for (IUnknown *object : {static_cast<IUnknown *>(fence), static_cast<IUnknown *>(list),
                             static_cast<IUnknown *>(allocator), static_cast<IUnknown *>(buffer),
                             static_cast<IUnknown *>(device)})
        if (object)
            object->Release();
    return done;
}
ID3D12CommandQueue *direct_queue() { return first_direct_queue.load(); }
HRESULT create_dxgi_factory(UINT flags, REFIID iid, void **factory) {
    return create_dxgi_factory_for(active_d3d12_vulkan.load(), flags, iid, factory);
}
D3D12_RESOURCE_STATES tracked_state(ID3D12Resource *resource, D3D12_RESOURCE_STATES unknown) {
    const std::lock_guard lock(state_mutex);
    const auto found = target_states.find(resource);
    return found == target_states.end() ? unknown : found->second;
}
void set_adapter_wrapper(AdapterWrapper wrapper) { adapter_wrapper = wrapper; }
namespace impl {
HRESULT WINAPI succeeded() { return S_OK; }
HRESULT WINAPI create_blob(SIZE_T size, void **blob) {
    using Create = HRESULT(WINAPI *)(SIZE_T, void **);
    static const auto create =
        reinterpret_cast<Create>(detail::host_export("d3dcompiler_47.dll", "D3DCreateBlob"));
    if (!blob)
        return E_INVALIDARG;
    *blob = nullptr;
    return create ? create(size, blob) : E_NOTIMPL;
}
struct ZeroMemoryRange {
    void *base_address;
    SIZE_T size_bytes;
};
HRESULT WINAPI zero_memory_x(UINT count, const ZeroMemoryRange *ranges, const void *, UINT) {
    if (count && !ranges)
        return E_INVALIDARG;
    for (UINT i = 0; i < count; ++i)
        if (ranges[i].base_address && ranges[i].size_bytes)
            std::memset(ranges[i].base_address, 0, ranges[i].size_bytes);
    return S_OK;
}
HRESULT WINAPI no_debug_interface(REFIID, void **debug) {
    if (debug)
        *debug = nullptr;
    return E_NOINTERFACE;
}
UINT WINAPI framebuffer_preserve_bytes() { return 0; }
HRESULT WINAPI pix_entry_points(void *) { return E_NOINTERFACE; }
HRESULT WINAPI dxgix_frame_statistics(UINT count, void *statistics) {
    if (statistics)
        std::memset(statistics, 0, std::size_t{count} * 0x70);
    return S_OK;
}
template <class Interface> void *iid_of() {
    static const GUID iid = __uuidof(Interface);
    return const_cast<GUID *>(&iid);
}
} // namespace impl

using namespace impl;
void install(Registry &registry, std::string_view module, Target target) {
    console = target;
    const std::pair<const char *, void *> functions[] = {
        {"D3D12XboxCreateDevice", reinterpret_cast<void *>(&xbox_create_device)},
        {"D3D12CreateDevice", reinterpret_cast<void *>(&create_device_12)},
        {"D3D12GetDebugInterface", reinterpret_cast<void *>(&no_debug_interface)},
        {"D3D12XboxSetProcessDebugFlags", reinterpret_cast<void *>(&succeeded)},
        {"D3D12XboxGetProcessDebugFlags", reinterpret_cast<void *>(&succeeded)},
        {"D3D12XboxEnableMemoryProfiling", reinterpret_cast<void *>(&succeeded)},
        {"D3D12XboxUnloadDriverModule", reinterpret_cast<void *>(&succeeded)},
        {"D3D12ConfigureVirtualMemoryX", reinterpret_cast<void *>(&succeeded)},
        {"D3DConfigureVirtualMemory", reinterpret_cast<void *>(&succeeded)},
        {"D3DFlushEntireCpuCache", reinterpret_cast<void *>(&succeeded)},
        {"D3D10CreateBlob", reinterpret_cast<void *>(&create_blob)},
        {"D3D12EnableExperimentalFeatures", reinterpret_cast<void *>(&succeeded)},
        {"D3D12UploadCustomMicrocodeX", reinterpret_cast<void *>(&succeeded)},
        {"?D3DUploadCustomMicrocode@@YAJI_KPEBX0101@Z", reinterpret_cast<void *>(&succeeded)},
        {"D3D12ZeroMemoryX", reinterpret_cast<void *>(&zero_memory_x)},
        {"?D3D12ZeroMemoryX@@YAJIPEBUD3D12XBOX_ZERO_MEMORY_RANGE@@"
         "PEBUD3D12XBOX_ZERO_MEMORY_BUFFERS@@W4D3D12XBOX_ZERO_MEMORY_FLAGS@@@Z",
         reinterpret_cast<void *>(&zero_memory_x)},
        {"?GetFrameBufferPreserveMemorySizeBytes@@YAIXZ",
         reinterpret_cast<void *>(&framebuffer_preserve_bytes)},
        {"?PixGetPixieEntryPoints@@YAJPEAX@Z", reinterpret_cast<void *>(&pix_entry_points)},
        {"InternalDriverCallX", reinterpret_cast<void *>(&succeeded)},
        {"D3D12CreateRootSignatureDeserializer",
         reinterpret_cast<void *>(&root_signature_deserializer)},
        {"D3D12CreateVersionedRootSignatureDeserializer",
         reinterpret_cast<void *>(&versioned_root_signature_deserializer)},
        {"D3D12SerializeRootSignature", reinterpret_cast<void *>(&serialize_root_signature)},
        {"D3D12SerializeVersionedRootSignature",
         reinterpret_cast<void *>(&serialize_versioned_root_signature)},
        {"IID_IGraphicsUnknown", const_cast<GUID *>(&graphics_unknown)},
        {"IID_ID3D12XboxDmaCommandList", const_cast<GUID *>(&dma_command_list)},
        {"WKPDID_D3DDebugObjectNameW", const_cast<GUID *>(&debug_object_name)},
        {"IID_ID3D12CommandAllocator", iid_of<ID3D12CommandAllocator>()},
        {"IID_ID3D12CommandList", iid_of<ID3D12CommandList>()},
        {"IID_ID3D12CommandQueue", iid_of<ID3D12CommandQueue>()},
        {"IID_ID3D12Debug", iid_of<ID3D12Debug>()},
        {"IID_ID3D12DescriptorHeap", iid_of<ID3D12DescriptorHeap>()},
        {"IID_ID3D12Device", iid_of<ID3D12Device>()},
        {"IID_ID3D12DeviceChild", iid_of<ID3D12DeviceChild>()},
        {"IID_ID3D12Fence", iid_of<ID3D12Fence>()},
        {"IID_ID3D12GraphicsCommandList", iid_of<ID3D12GraphicsCommandList>()},
        {"IID_ID3D12Heap", iid_of<ID3D12Heap>()},
        {"IID_ID3D12Object", iid_of<ID3D12Object>()},
        {"IID_ID3D12Pageable", iid_of<ID3D12Pageable>()},
        {"IID_ID3D12PipelineState", iid_of<ID3D12PipelineState>()},
        {"IID_ID3D12Resource", iid_of<ID3D12Resource>()},
        {"IID_ID3D12RootSignature", iid_of<ID3D12RootSignature>()},
        {"IID_ID3D12RootSignatureDeserializer", iid_of<ID3D12RootSignatureDeserializer>()},
        {"IID_IDXGIAdapter", iid_of<IDXGIAdapter>()},
        {"IID_IDXGIAdapter1", iid_of<IDXGIAdapter1>()},
        {"IID_IDXGIAdapter2", iid_of<IDXGIAdapter2>()},
        {"IID_IDXGIDevice", iid_of<IDXGIDevice>()},
        {"IID_IDXGIDevice1", iid_of<IDXGIDevice1>()},
        {"IID_IDXGIDevice2", iid_of<IDXGIDevice2>()},
        {"IID_IDXGIDeviceSubObject", iid_of<IDXGIDeviceSubObject>()},
        {"IID_IDXGIFactory", iid_of<IDXGIFactory>()},
        {"IID_IDXGIFactory1", iid_of<IDXGIFactory1>()},
        {"IID_IDXGIFactory2", iid_of<IDXGIFactory2>()},
        {"IID_IDXGIObject", iid_of<IDXGIObject>()},
        {"IID_IDXGISwapChain", iid_of<IDXGISwapChain>()},
        {"IID_IDXGISwapChain1", iid_of<IDXGISwapChain1>()}};
    for (const auto &[name, function] : functions)
        registry.add(module, name, function);
    if (target == Target::scarlett) {
        registry.add(module, "DXGIXGetFrameStatistics",
                     reinterpret_cast<void *>(&dxgix_frame_statistics));
        registry.add(module, "DXGIXPresentArray", reinterpret_cast<void *>(&succeeded));
        registry.add(module, "DXGIXSetFrameNotification", reinterpret_cast<void *>(&succeeded));
        registry.add(module, "DXGIXSetVLineNotification", reinterpret_cast<void *>(&succeeded));
    }
}
} // namespace xv::runtime::modules::d3d12x

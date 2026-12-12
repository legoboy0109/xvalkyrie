#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

// A pipeline is made for a count of samples, and the host draws nothing with one into
// targets of another count. The console draws: Forza Horizon 4 makes the pipelines of its
// world for one sample and draws with them into targets of four. So a list knows the count
// of the targets bound to it, and the title's pipeline is made again for that count the
// first time it is set against it.
namespace xv::runtime::modules::d3d12x {
namespace impl {
namespace {
// the host's view handle -> the samples of what it is a view of (with target_mutex)
std::map<std::uint64_t, UINT> samples_of;
std::mutex sample_making_mutex; // one pipeline is made for a count at a time
} // namespace

void note_view_samples(std::uint64_t host_view, ID3D12Resource *resource) {
    const UINT samples = resource ? resource->GetDesc().SampleDesc.Count : 0;
    const std::lock_guard lock(target_mutex);
    if (samples)
        samples_of[host_view] = samples;
    else
        samples_of.erase(host_view);
}
void copy_view_samples(std::uint64_t to_host_view, std::uint64_t from_host_view) {
    const std::lock_guard lock(target_mutex);
    if (const auto found = samples_of.find(from_host_view); found != samples_of.end())
        samples_of[to_host_view] = found->second;
    else
        samples_of.erase(to_host_view);
}
UINT view_samples(std::uint64_t host_view) {
    const std::lock_guard lock(target_mutex);
    const auto found = samples_of.find(host_view);
    return found == samples_of.end() ? 0 : found->second;
}
ID3D12PipelineState *pipeline_for_samples(ID3D12PipelineState *state, UINT samples) {
    if (!state || !samples || samples > 8 || (samples & (samples - 1)))
        return state;
    const auto slot = static_cast<std::size_t>(std::countr_zero(samples));
    // what is known of the pipeline: nothing for one that computes, or the one to use
    const auto ready = [&](bool &known) -> ID3D12PipelineState * {
        const std::lock_guard lock(kept_mutex);
        const auto found = kept_pipelines.find(state);
        known = true;
        if (found == kept_pipelines.end() || found->second.desc.SampleDesc.Count == samples)
            return state;
        if (found->second.tried_samples >> slot & 1)
            return found->second.for_samples[slot] ? found->second.for_samples[slot] : state;
        known = false;
        return state;
    };
    bool known = false;
    if (auto *const use = ready(known); known)
        return use;
    const std::lock_guard making(sample_making_mutex);
    if (auto *const use = ready(known); known)
        return use;
    // The description is the kept one's own: its shaders and elements stay where they are
    // for as long as the pipeline is the title's, which it is while it is being set
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
    {
        const std::lock_guard lock(kept_mutex);
        desc = kept_pipelines.find(state)->second.desc;
    }
    const UINT made_for = desc.SampleDesc.Count;
    desc.SampleDesc = {samples, 0};
    desc.CachedPSO = {};
    auto *const device = d3d12_device.load();
    ID3D12PipelineState *made = nullptr;
    HRESULT result = E_FAIL;
    if (device) {
        using Create = HRESULT(STDMETHODCALLTYPE *)(
            void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
        const auto key = graphics_pipeline_key(desc);
        if (key && try_load_graphics_pso_library(device, key, desc, IID_PPV_ARGS(&made)) && made) {
            result = S_OK;
        } else {
            result = with_driver_blob(key, desc.CachedPSO, reinterpret_cast<void **>(&made), [&] {
                return original<Create>(device, 10)(device, &desc, IID_PPV_ARGS(&made));
            });
            if (SUCCEEDED(result) && made && key)
                store_pso_in_library(device, key, made);
        }
    }
    if (static std::atomic<bool> told{false}; SUCCEEDED(result) && made && !told.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] the title draws with a pipeline made for %u sample(s) into "
                     "targets of %u: such pipelines are made again for the targets' count\n",
                     made_for, samples);
        std::fflush(stderr);
    }
    if (static std::atomic<int> shown{0}; (FAILED(result) || !made) && shown++ < 4) {
        std::fprintf(stderr,
                     "[Runtime] a pipeline made for %u sample(s) could not be made for %u "
                     "(0x%08lx): what it draws into such targets is left out\n",
                     made_for, samples, static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    const std::lock_guard lock(kept_mutex);
    auto &kept = kept_pipelines[state];
    kept.tried_samples |= static_cast<std::uint8_t>(1u << slot);
    kept.for_samples[slot] = SUCCEEDED(result) ? made : nullptr;
    return kept.for_samples[slot] ? kept.for_samples[slot] : state;
}
void bind_targets(ListProxy *list, std::uint64_t first_host_view) {
    const UINT samples = first_host_view ? view_samples(first_host_view) : 0;
    if (samples == list->target_samples)
        return;
    list->target_samples = samples;
    if (!list->pipeline || list->no_pipeline)
        return;
    auto *const use = pipeline_for_samples(list->pipeline, samples);
    if (use != list->drawn) {
        list->drawn = use;
        list->host->SetPipelineState(use);
    }
}
} // namespace impl
} // namespace xv::runtime::modules::d3d12x

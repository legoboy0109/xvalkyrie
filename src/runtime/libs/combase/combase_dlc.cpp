#include "runtime/libs/combase/combase_dlc.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/combase/combase_collection.hpp"
#include "runtime/libs/combase/combase_placeholder.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <inspectable.h>
#include <intrin.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <weakreference.h>
#include <windows.h>
#include <winstring.h>

// Add-ons of an Xbox One (ERA) title: Windows.Xbox.Management.Deployment. A title asks the
// DownloadableContentPackageManager for the installed packages and looks among them for the
// ones it knows, by an ID that is in its own code. Which add-ons there are is the title's
// "dlc" setting; what a package answers is below, and docs/research/era-title.md says where
// each method number comes from.
// An add-on with files of its own is mounted by the title, which is then told the folder
// it was unpacked to and opens the files there itself.
namespace xv::runtime::durango::winrt {
namespace {
constexpr std::size_t method_count = 40;
constexpr wchar_t package_class[] =
    L"Windows.Xbox.Management.Deployment.DownloadableContentPackage";
constexpr GUID unknown_iid{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr GUID inspectable_iid{
    0xaf86e2e0, 0xb12d, 0x4c6a, {0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90}};
constexpr GUID agile_iid{
    0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

// One installed add-on, as the title holds it. A title gets the object from the list and
// calls it as it is, so the methods are those of the interface the list has: the
// IDownloadableContentPackage of its SDK.
struct Package {
    void *const *vtable;
    std::atomic<unsigned long> references{1};
    std::wstring id;
    // Where the add-on's files are, which the title gets when it mounts the add-on (see
    // `call`): empty for an add-on that is a license and no files.
    std::filesystem::path folder;
    // the title has mounted it, and was told where its files are
    mutable std::atomic<bool> mounted{false};
};

HRESULT string(const std::wstring &text, void *result) {
    return WindowsCreateString(text.c_str(), static_cast<UINT32>(text.size()),
                               static_cast<HSTRING *>(result));
}
// The methods of a package that are known, by number from 0 = QueryInterface; nothing for
// the others. To teach it one more, add its number here.
std::optional<HRESULT> call(const Package &self, std::size_t method, void *first, void *second) {
    switch (method) {
    case 8: // HRESULT get(HSTRING *): the ID a title tells its add-ons apart by
        return string(self.id, first);
    case 10: // HRESULT get(HSTRING *): asked of a mounted add-on (method 11 said true); the
             // string goes to the title's own file layer with a name for the add-on - where
             // it is mounted, the same place mounting it gave
        if (self.folder.empty())
            break;
        return string(self.folder.wstring(), first);
    case 11: // HRESULT get(bool *): whether it is mounted. Forza Horizon 4 mounts an add-on
             // (method 17) only when this is false, and reads its files only once it is true.
        *static_cast<std::uint8_t *>(first) = self.mounted.load() ? 1 : 0;
        return S_OK;
    case 17: // HRESULT(HSTRING *): asked when method 11 said false, and method 11 is asked
             // again after it - mounting the add-on, which gives the start of the paths its
             // files are opened by. Here that is the folder the add-on was unpacked to.
        if (self.folder.empty())
            break;
        self.mounted.store(true);
        return string(self.folder.wstring(), first);
    case 19: // CheckLicense(bool *is_trial, bool *licensed): owned outright, like the title
        *static_cast<std::uint8_t *>(first) = 0;
        *static_cast<std::uint8_t *>(second) = 1;
        return S_OK;
    case 20: { // HRESULT add(handler, token *): an event of the mounted add-on Forza Horizon 4
               // registers for right after mounting. Nothing here raises it: an add-on the
               // title was told about stays where it is.
        static std::atomic<std::int64_t> tokens{0};
        const std::int64_t token = ++tokens;
        std::memcpy(second, &token, sizeof token);
        return S_OK;
    }
    }
    return std::nullopt;
}

HRESULT STDMETHODCALLTYPE query(Package *self, const GUID &iid, void **object) {
    if (!object)
        return E_POINTER;
    *object = nullptr;
    if (iid == unknown_iid || iid == inspectable_iid || iid == agile_iid) {
        ++self->references;
        *object = self;
        return S_OK;
    }
    if (iid == __uuidof(IWeakReferenceSource))
        return weak_reference_source(self, object);
    // an interface of a package nobody has met: a placeholder, which reports who asks
    return placeholder_interface(package_class, iid, object);
}
ULONG STDMETHODCALLTYPE add_ref(Package *self) { return ++self->references; }
ULONG STDMETHODCALLTYPE release(Package *self) {
    const auto left = --self->references;
    if (!left)
        delete self;
    return left;
}
HRESULT STDMETHODCALLTYPE get_iids(Package *, ULONG *count, GUID **iids) {
    *count = 0;
    *iids = nullptr;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE get_class_name(Package *, HSTRING *name) {
    return string(package_class, name);
}
HRESULT STDMETHODCALLTYPE get_trust_level(Package *, int *level) {
    *level = 0;
    return S_OK;
}
template <std::size_t Index>
HRESULT STDMETHODCALLTYPE method(Package *self, void *first, void *second) {
    // XV_WINRT_TRACE: the known methods as well, which say nothing otherwise - what a title
    // asks of its add-ons, and from where, is how the next method gets known
    static const bool tracing = std::getenv("XV_WINRT_TRACE") != nullptr;
    if (static std::atomic<int> shown{0}; tracing && shown++ < 24) {
        std::fprintf(stderr, "[Runtime] add-on %ls: method %zu (%p, %p) from %s\n",
                     self->id.c_str(), Index, first, second,
                     xv::runtime::detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    if (const auto result = call(*self, Index, first, second))
        return *result;
    return unknown_method(package_class, "IDownloadableContentPackage", Index, first, second,
                          _ReturnAddress());
}
template <std::size_t... Index>
constexpr std::array<void *, method_count> make_vtable(std::index_sequence<Index...>) {
    return {reinterpret_cast<void *>(&query),
            reinterpret_cast<void *>(&add_ref),
            reinterpret_cast<void *>(&release),
            reinterpret_cast<void *>(&get_iids),
            reinterpret_cast<void *>(&get_class_name),
            reinterpret_cast<void *>(&get_trust_level),
            reinterpret_cast<void *>(&method<Index + 6>)...};
}
const std::array<void *, method_count> vtable =
    make_vtable(std::make_index_sequence<method_count - 6>{});
} // namespace

void *dlc_package(const Dlc &dlc) {
    return new Package{vtable.data(), 1, std::wstring(dlc.id.begin(), dlc.id.end()), dlc.folder};
}
void *dlc_packages() {
    std::vector<IInspectable *> packages;
    for (const auto &dlc : installed_dlc())
        packages.push_back(static_cast<IInspectable *>(dlc_package(dlc)));
    return make_vector_view(std::move(packages));
}
} // namespace xv::runtime::durango::winrt

#include "runtime/libs/combase/combase_system_ui.hpp"
#include "backends/surface/surface.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/combase/combase_async.hpp"
#include "runtime/libs/combase/combase_collection.hpp"
#include "runtime/libs/combase/combase_inert.hpp"
#include "runtime/libs/combase/combase_object.hpp"
#include "runtime/libs/combase/combase_placeholder.hpp"
#include "runtime/libs/winhttp/winhttp.hpp"
#include "runtime/libs/winhttp/winhttp_achievements.hpp"
#include <activation.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mmdeviceapi.h>
#include <optional>
#include <robuffer.h>
#include <string>
#include <thread>
#include <utility>
#include <windows.h>
#include <windows.storage.streams.h>
#include <windows.ui.popups.h>
#include <winsock2.h>
#include <winstring.h>
#include <wrl/wrappers/corewrappers.h>
#include <ws2tcpip.h>

namespace xv::runtime::durango::winrt {
namespace {
using Microsoft::WRL::Make;
using Microsoft::WRL::Wrappers::HString;

DEFINE_GUID(IID_IKeyboardOptions, 0x74782f58, 0xda5d, 0x4e31, 0x9e, 0x6e, 0xbd, 0x10, 0xc9, 0x1f,
            0x1b, 0xe7);
MIDL_INTERFACE("74782F58-DA5D-4E31-9E6E-BD10C91F1BE7")
IKeyboardOptions : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DefaultText(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_DefaultText(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_TitleText(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_TitleText(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DescriptionText(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_DescriptionText(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MaxLength(UINT32 * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_MaxLength(UINT32 value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LengthIndicatorVisibility(boolean * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_LengthIndicatorVisibility(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LengthIndicatorThreshold(UINT32 * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_LengthIndicatorThreshold(UINT32 value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_InputScope(UINT32 * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_InputScope(UINT32 value) = 0;
};
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(xv::runtime::durango::winrt::IKeyboardOptions, 0x74782f58, 0xda5d, 0x4e31, 0x9e,
                0x6e, 0xbd, 0x10, 0xc9, 0x1f, 0x1b, 0xe7);
#endif // __CRT_UUID_DECL

class KeyboardOptions : public Class<KeyboardOptions, IKeyboardOptions> {
  public:
    static constexpr wchar_t name[] = L"Windows.Xbox.UI.KeyboardOptions";
    STDMETHODIMP get_DefaultText(HSTRING *value) override { return text_.CopyTo(value); }
    STDMETHODIMP put_DefaultText(HSTRING value) override { return text_.Set(value); }
    STDMETHODIMP get_TitleText(HSTRING *value) override { return title_.CopyTo(value); }
    STDMETHODIMP put_TitleText(HSTRING value) override { return title_.Set(value); }
    STDMETHODIMP get_DescriptionText(HSTRING *value) override { return description_.CopyTo(value); }
    STDMETHODIMP put_DescriptionText(HSTRING value) override { return description_.Set(value); }
    STDMETHODIMP get_MaxLength(UINT32 *value) override { return get(max_length_, value); }
    STDMETHODIMP put_MaxLength(UINT32 value) override { return put(max_length_, value); }
    STDMETHODIMP get_LengthIndicatorVisibility(boolean *value) override {
        return get(indicator_, value);
    }
    STDMETHODIMP put_LengthIndicatorVisibility(boolean value) override {
        return put(indicator_, value);
    }
    STDMETHODIMP get_LengthIndicatorThreshold(UINT32 *value) override {
        return get(threshold_, value);
    }
    STDMETHODIMP put_LengthIndicatorThreshold(UINT32 value) override {
        return put(threshold_, value);
    }
    STDMETHODIMP get_InputScope(UINT32 *value) override { return get(scope_, value); }
    STDMETHODIMP put_InputScope(UINT32 value) override { return put(scope_, value); }

  private:
    template <class T> static HRESULT get(T field, T *value) {
        if (!value)
            return E_POINTER;
        *value = field;
        return S_OK;
    }
    template <class T> static HRESULT put(T &field, T value) {
        field = value;
        return S_OK;
    }
    HString text_, title_, description_;
    UINT32 max_length_ = 0, threshold_ = 0, scope_ = 0;
    boolean indicator_ = false;
};
class KeyboardOptionsFactory : public Class<KeyboardOptionsFactory, IActivationFactory> {
  public:
    static constexpr wchar_t name[] = L"Windows.Xbox.UI.KeyboardOptions";
    STDMETHODIMP ActivateInstance(IInspectable **instance) override {
        if (!instance)
            return E_POINTER;
        *instance = Make<KeyboardOptions>().Detach();
        return S_OK;
    }
};

std::wstring text(HSTRING value) {
    UINT32 length = 0;
    const auto *raw = WindowsGetStringRawBuffer(value, &length);
    return {raw, length};
}
// Windows.UI.Popups.MessageDialog: what a title has to say is logged, and the dialog is
// answered at once with no command.
namespace popups = ABI::Windows::UI::Popups;
class MessageDialog : public Class<MessageDialog, popups::IMessageDialog> {
  public:
    static constexpr wchar_t name[] = L"Windows.UI.Popups.MessageDialog";
    MessageDialog(HSTRING content, HSTRING title) {
        content_.Set(content);
        title_.Set(title);
    }
    STDMETHODIMP get_Title(HSTRING *value) override { return title_.CopyTo(value); }
    STDMETHODIMP put_Title(HSTRING value) override { return title_.Set(value); }
    STDMETHODIMP get_Commands(
        ABI::Windows::Foundation::Collections::IVector<popups::IUICommand *> **value) override {
        if (!commands_)
            commands_ = static_cast<IUnknown *>(make_vector());
        commands_->AddRef();
        *value =
            static_cast<ABI::Windows::Foundation::Collections::IVector<popups::IUICommand *> *>(
                static_cast<void *>(commands_));
        return S_OK;
    }
    STDMETHODIMP get_DefaultCommandIndex(UINT32 *value) override {
        *value = default_;
        return S_OK;
    }
    STDMETHODIMP put_DefaultCommandIndex(UINT32 value) override {
        default_ = value;
        return S_OK;
    }
    STDMETHODIMP get_CancelCommandIndex(UINT32 *value) override {
        *value = cancel_;
        return S_OK;
    }
    STDMETHODIMP put_CancelCommandIndex(UINT32 value) override {
        cancel_ = value;
        return S_OK;
    }
    STDMETHODIMP get_Content(HSTRING *value) override { return content_.CopyTo(value); }
    STDMETHODIMP put_Content(HSTRING value) override { return content_.Set(value); }
    STDMETHODIMP
    ShowAsync(
        ABI::Windows::Foundation::IAsyncOperation<popups::IUICommand *> **operation) override {
        std::fprintf(stderr, "[Runtime] message dialog: \"%ls\": \"%ls\", answered at once\n",
                     text(title_.Get()).c_str(), text(content_.Get()).c_str());
        std::fflush(stderr);
        *operation = static_cast<ABI::Windows::Foundation::IAsyncOperation<popups::IUICommand *> *>(
            make_completed_operation(nullptr));
        return S_OK;
    }
    STDMETHODIMP get_Options(popups::MessageDialogOptions *value) override {
        *value = options_;
        return S_OK;
    }
    STDMETHODIMP put_Options(popups::MessageDialogOptions value) override {
        options_ = value;
        return S_OK;
    }

  private:
    HString content_, title_;
    IUnknown *commands_ = nullptr;
    UINT32 default_ = 0, cancel_ = 0xffffffff;
    popups::MessageDialogOptions options_{};
};
class UICommand : public Class<UICommand, popups::IUICommand> {
  public:
    static constexpr wchar_t name[] = L"Windows.UI.Popups.UICommand";
    UICommand(HSTRING label, popups::IUICommandInvokedHandler *handler, IInspectable *id)
        : handler_(handler), id_(id) {
        label_.Set(label);
    }
    STDMETHODIMP get_Label(HSTRING *value) override { return label_.CopyTo(value); }
    STDMETHODIMP put_Label(HSTRING value) override { return label_.Set(value); }
    STDMETHODIMP get_Invoked(popups::IUICommandInvokedHandler **value) override {
        return handler_.CopyTo(value);
    }
    STDMETHODIMP put_Invoked(popups::IUICommandInvokedHandler *value) override {
        handler_ = value;
        return S_OK;
    }
    STDMETHODIMP get_Id(IInspectable **value) override { return id_.CopyTo(value); }
    STDMETHODIMP put_Id(IInspectable *value) override {
        id_ = value;
        return S_OK;
    }

  private:
    HString label_;
    Microsoft::WRL::ComPtr<popups::IUICommandInvokedHandler> handler_;
    Microsoft::WRL::ComPtr<IInspectable> id_;
};
class UICommandFactory
    : public Class<UICommandFactory, IActivationFactory, popups::IUICommandFactory> {
  public:
    static constexpr wchar_t name[] = L"Windows.UI.Popups.UICommand";
    STDMETHODIMP ActivateInstance(IInspectable **instance) override {
        if (!instance)
            return E_POINTER;
        *instance = Make<UICommand>(nullptr, nullptr, nullptr).Detach();
        return S_OK;
    }
    STDMETHODIMP Create(HSTRING label, popups::IUICommand **command) override {
        return CreateWithHandlerAndId(label, nullptr, nullptr, command);
    }
    STDMETHODIMP CreateWithHandler(HSTRING label, popups::IUICommandInvokedHandler *handler,
                                   popups::IUICommand **command) override {
        return CreateWithHandlerAndId(label, handler, nullptr, command);
    }
    STDMETHODIMP CreateWithHandlerAndId(HSTRING label, popups::IUICommandInvokedHandler *handler,
                                        IInspectable *id, popups::IUICommand **command) override {
        if (!command)
            return E_POINTER;
        *command = Make<UICommand>(label, handler, id).Detach();
        return S_OK;
    }
};
class MessageDialogFactory
    : public Class<MessageDialogFactory, IActivationFactory, popups::IMessageDialogFactory> {
  public:
    static constexpr wchar_t name[] = L"Windows.UI.Popups.MessageDialog";
    STDMETHODIMP ActivateInstance(IInspectable **) override { return E_NOTIMPL; }
    STDMETHODIMP Create(HSTRING content, popups::IMessageDialog **dialog) override {
        return CreateWithTitle(content, nullptr, dialog);
    }
    STDMETHODIMP CreateWithTitle(HSTRING content, HSTRING title,
                                 popups::IMessageDialog **dialog) override {
        if (!dialog)
            return E_POINTER;
        *dialog = Make<MessageDialog>(content, title).Detach();
        return S_OK;
    }
};
// input scopes: number 0x1d, password 0x1f, telephone number 0x20
void *keyboard(surface::TextRequest request, std::uint32_t scope) {
    request.password = scope == 0x1f;
    request.digits = scope == 0x1d || scope == 0x20;
    const bool ask = console_settings().keyboard_dialog;
    std::fprintf(stderr, "[Runtime] system keyboard: \"%ls\"%s\n", request.title.c_str(),
                 ask ? "" : ", answered with the default text");
    std::fflush(stderr);
    return make_text_operation([request = std::move(request), ask](auto finish) mutable {
        if (!ask)
            return finish(request.text);
        auto fallback = request.text;
        // cancelled: the suggested text
        surface::ask_text(std::move(request),
                          [finish, fallback](std::optional<std::wstring> entered) {
                              finish(entered.value_or(fallback));
                          });
    });
}
// on a thread of its own for COM
std::wstring communications_output() {
    std::wstring id;
    std::thread([&] {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
            return;
        IMMDeviceEnumerator *devices = nullptr;
        IMMDevice *device = nullptr;
        wchar_t *name = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&devices))) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eCommunications, &device)) &&
            SUCCEEDED(device->GetId(&name)))
            id = name;
        CoTaskMemFree(name);
        if (device)
            device->Release();
        if (devices)
            devices->Release();
        CoUninitialize();
    }).join();
    return id;
}
} // namespace

std::wstring console_string(std::wstring_view key) {
    const auto &settings = console_settings();
    if (key == L"gamertag")
        return settings.gamertag;
    if (key == L"xbox_user_id")
        return settings.xbox_user_id;
    if (key == L"xbox_user_hash" || key == L"xsts_token") {
        const auto id_num = std::wcstoull(settings.xbox_user_id.c_str(), nullptr, 10);
        wchar_t hash[32];
        std::swprintf(hash, std::size(hash), L"%016llx", static_cast<unsigned long long>(id_num));
        if (key == L"xbox_user_hash")
            return hash;
        return std::wstring(L"XBL3.0 x=") + hash +
               L";eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJ4dWlkIjoi" + hash + L"In0.xvalkyrie";
    }
    if (key == L"age_group_text") {
        static constexpr const wchar_t *groups[] = {L"Unknown", L"Child", L"Teen", L"Adult"};
        return groups[std::min(settings.age_group, 3u)];
    }
    if (key == L"privileges_text") {
        return settings.account_tier == 0
                   ? L"190 191 193 198 199 200 203 204 205 206 207 208 211 214 217 220 224 227 "
                     L"228 235 238 245 247 249 252 254 255"
                   : L"190 191 198 199 200 205 206 208 211 214 220 238 245 247 249 252 255";
    }
    if (key == L"local_ip") {
        char host_buf[256] = "";
        if (gethostname(host_buf, sizeof host_buf) == 0) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            addrinfo *res = nullptr;
            if (getaddrinfo(host_buf, nullptr, &hints, &res) == 0 && res) {
                char ip[64] = "";
                inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(res->ai_addr)->sin_addr, ip,
                          sizeof ip);
                freeaddrinfo(res);
                if (*ip)
                    return std::wstring(ip, ip + std::strlen(ip));
            }
        }
        return L"192.168.1.100";
    }
    // ApplicationData's folders, inside the title's save folder
    for (const auto &[name, folder] :
         {std::pair{L"local_folder", L"LocalState"}, std::pair{L"roaming_folder", L"RoamingState"},
          std::pair{L"temporary_folder", L"TempState"}})
        if (key == name) {
            const auto path = save_directory() / folder;
            std::error_code error;
            std::filesystem::create_directories(path, error);
            return path.wstring();
        }
    if (key == L"local_folder_name")
        return L"LocalState";
    if (key == L"package_folder" || key == L"package_folder_name") {
        std::error_code error;
        const auto folder = package_directory(std::filesystem::current_path(error));
        return key == L"package_folder" ? folder.wstring() : folder.filename().wstring();
    }
    if (key == L"audio_device_id") {
        static const auto id = communications_output();
        return id;
    }
    return {};
}
namespace {
std::atomic<std::uint32_t> last_gamerpic_bytes{2150};
std::atomic<std::uint32_t> last_gamerpic_status{0};
} // namespace
std::uint32_t console_number(std::wstring_view key) {
    const auto &settings = console_settings();
    if (key == L"gamerscore")
        return settings.gamerscore;
    if (key == L"age_group")
        return settings.age_group;
    if (key == L"reputation")
        return settings.reputation;
    if (key == L"is_guest")
        return settings.account_tier == 2 ? 1u : 0u;
    if (key == L"gamerpic_bytes")
        return last_gamerpic_bytes.load();
    if (key == L"gamerpic_status")
        return last_gamerpic_status.load();
    if (key == L"connectivity_level") {
        const auto mode = modules::effective_network_mode();
        return mode == NetworkMode::offline ? 0u : mode == NetworkMode::local ? 1u : 3u;
    }
    return 0;
}
void *audio_devices() {
    if (!console_settings().headset)
        return make_vector_view({});
    return make_vector_view(
        {static_cast<IInspectable *>(shared_placeholder(L"Windows.Xbox.System.AudioDeviceInfo"))});
}
void *user_privileges() {
    const auto tier = console_settings().account_tier;
    if (tier == 2)
        return make_u32_vector_view({});
    std::vector<std::uint32_t> list{190, 191, 193, 198, 199, 200, 203, 204, 205,
                                    206, 207, 208, 211, 214, 217, 220, 224, 227,
                                    228, 235, 238, 245, 247, 249, 252, 255};
    if (tier == 0)
        list.push_back(254);
    return make_u32_vector_view(std::move(list));
}
void *gamer_picture_operation(std::uint32_t picture_size, void *buffer_object) {
    static constexpr std::uint32_t dims[] = {64, 64, 208, 424, 64};
    const auto dim = dims[std::min<std::size_t>(picture_size, 4)];
    const auto png = modules::make_gamerpic_png(dim);
    last_gamerpic_bytes.store(static_cast<std::uint32_t>(png.size()));
    std::uint32_t status =
        static_cast<std::uint32_t>(HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    if (auto *const unk = static_cast<IUnknown *>(buffer_object)) {
        ABI::Windows::Storage::Streams::IBuffer *ibuf = nullptr;
        Windows::Storage::Streams::IBufferByteAccess *access = nullptr;
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&ibuf)))) {
            UINT32 cap = 0;
            ibuf->get_Capacity(&cap);
            if (cap >= png.size() && SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&access)))) {
                byte *raw = nullptr;
                if (SUCCEEDED(access->Buffer(&raw)) && raw) {
                    std::memcpy(raw, png.data(), png.size());
                    ibuf->put_Length(static_cast<UINT32>(png.size()));
                    status = 0;
                }
                access->Release();
            }
            ibuf->Release();
        }
    }
    last_gamerpic_status.store(status);
    return make_completed_operation(
        make_placeholder(L"Windows.Xbox.System.GetPictureResult", direct));
}
void *network_profiles() {
    if (modules::effective_network_mode() == NetworkMode::offline)
        return make_vector_view({});
    return make_vector_view({static_cast<IInspectable *>(
        shared_placeholder(L"Windows.Networking.Connectivity.ConnectionProfile"))});
}
void *internet_profile() {
    if (modules::effective_network_mode() == NetworkMode::offline)
        return nullptr;
    return shared_placeholder(L"Windows.Networking.Connectivity.ConnectionProfile");
}
void *network_names() { return make_string_vector_view({L"Ethernet"}); }
void *host_names() {
    if (modules::effective_network_mode() == NetworkMode::offline)
        return make_vector_view({});
    return make_vector_view(
        {static_cast<IInspectable *>(shared_placeholder(L"Windows.Networking.HostName"))});
}
void *token_and_signature_operation() {
    if (modules::effective_network_mode() == NetworkMode::offline)
        return make_failed_operation(HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));
    return make_completed_operation(
        make_placeholder(L"Windows.Xbox.System.GetTokenAndSignatureResult", direct));
}
void *show_keyboard(HSTRING value, HSTRING title, HSTRING description, std::uint32_t scope) {
    return keyboard({text(title), text(description), text(value)}, scope);
}
void *show_keyboard_with_options(void *object) {
    auto *const unknown = static_cast<IInspectable *>(object);
    IKeyboardOptions *options = nullptr;
    if (!unknown || FAILED(unknown->QueryInterface(IID_PPV_ARGS(&options))))
        return make_failed_operation(E_INVALIDARG);
    HString value, title, description;
    UINT32 scope = 0, max_length = 0;
    options->get_DefaultText(value.GetAddressOf());
    options->get_TitleText(title.GetAddressOf());
    options->get_DescriptionText(description.GetAddressOf());
    options->get_InputScope(&scope);
    options->get_MaxLength(&max_length);
    options->Release();
    surface::TextRequest request{text(title.Get()), text(description.Get()), text(value.Get())};
    request.max_length = max_length;
    return keyboard(std::move(request), scope);
}
IInspectable *system_ui_class(std::wstring_view name) {
    static const auto options = Make<KeyboardOptionsFactory>();
    static const auto dialogs = Make<MessageDialogFactory>();
    if (name == MessageDialogFactory::name)
        return static_cast<IActivationFactory *>(dialogs.Get());
    static const auto commands = Make<UICommandFactory>();
    if (name == UICommandFactory::name)
        return static_cast<IActivationFactory *>(commands.Get());
    return name == KeyboardOptionsFactory::name ? static_cast<IActivationFactory *>(options.Get())
                                                : nullptr;
}
} // namespace xv::runtime::durango::winrt

#include "runtime/common/runtime.hpp"
#include "runtime/libs/winhttp/winhttp.hpp"
#include "runtime/libs/winhttp/winhttp_achievements.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <memory>
#include <msxml6.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <winsock2.h>

#include <windows.h>
#include <winhttp.h>

namespace xv::runtime::modules {
namespace {
constexpr DWORD winhttp_cannot_connect = 12029; // ERROR_WINHTTP_CANNOT_CONNECT

std::string utf8_from_wide(std::wstring_view wide) {
    if (wide.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(0, size)), '\0');
    if (size > 0)
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(),
                            size, nullptr, nullptr);
    return out;
}

std::wstring wide_from_utf8(std::string_view text) {
    if (text.empty())
        return {};
    const int size =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(0, size)), L'\0');
    if (size > 0)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                            size);
    return out;
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (auto &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

bool is_xbox_live_host(std::string_view host) {
    auto clean = lower_ascii(host);
    if (const auto colon = clean.find(':'); colon != std::string::npos)
        clean.resize(colon);
    for (const std::string_view domain :
         {"xboxlive.com", "xboxservices.com", "xboxab.com", "playfabapi.com"}) {
        if (clean == domain ||
            (clean.size() > domain.size() && clean[clean.size() - domain.size() - 1] == '.' &&
             ends_with(clean, domain)))
            return true;
    }
    return false;
}

struct ParsedUrl {
    std::string host;
    std::string path;
};

ParsedUrl split_url(std::wstring_view url) {
    const auto utf8 = utf8_from_wide(url);
    std::string_view rest = utf8;
    if (const auto scheme = rest.find("://"); scheme != std::string_view::npos)
        rest.remove_prefix(scheme + 3);
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos)
        return {std::string(rest), "/"};
    return {std::string(rest.substr(0, slash)), std::string(rest.substr(slash))};
}

struct HttpReply {
    DWORD status = 200;
    std::wstring status_text = L"OK";
    std::string content_type = "application/json; charset=utf-8";
    std::vector<std::uint8_t> body;
};

HttpReply json_reply(const nlohmann::json &doc, DWORD status = 200,
                     const wchar_t *status_text = L"OK") {
    const auto dumped = doc.dump();
    return {status, status_text, "application/json; charset=utf-8",
            std::vector<std::uint8_t>(dumped.begin(), dumped.end())};
}

std::filesystem::path title_storage_blob_path(std::string_view url_path) {
    auto base = save_directory();
    if (base.empty())
        base = std::filesystem::temp_directory_path() / "xvalkyrie-saves";
    base /= "TitleStorage";
    std::string clean(url_path);
    if (const auto q = clean.find('?'); q != std::string::npos)
        clean.resize(q);
    for (auto &c : clean)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_' &&
            c != ',')
            c = '_';
    if (clean.empty())
        clean = "blob";
    return base / clean;
}

HttpReply xbox_live_service(std::string_view method, std::string_view host, std::string_view path,
                            std::span<const std::uint8_t> request_body) {
    const auto low_host = lower_ascii(host);
    const auto low_path = lower_ascii(path);
    const auto verb = lower_ascii(method);
    const auto &settings = console_settings();
    const auto xuid = utf8_from_wide(settings.xbox_user_id);
    const auto gamertag = utf8_from_wide(settings.gamertag);

    static std::atomic<int> logged{0};
    if (logged++ < 40) {
        std::fprintf(stderr, "[Runtime] Xbox Live %.*s https://%.*s%.*s\n",
                     static_cast<int>(method.size()), method.data(), static_cast<int>(host.size()),
                     host.data(), static_cast<int>(std::min<std::size_t>(path.size(), 96)),
                     path.data());
        std::fflush(stderr);
    }

    if (low_host.starts_with("achievements.")) {
        if (verb == "post" || verb == "put") {
            try {
                const std::string_view text(reinterpret_cast<const char *>(request_body.data()),
                                            request_body.size());
                const auto doc = nlohmann::json::parse(text);
                if (doc.is_object() && doc.contains("achievements") &&
                    doc["achievements"].is_array()) {
                    for (const auto &item : doc["achievements"]) {
                        if (!item.is_object())
                            continue;
                        std::string id;
                        if (item.contains("id")) {
                            if (item["id"].is_string())
                                id = item["id"].get<std::string>();
                            else if (item["id"].is_number())
                                id = std::to_string(item["id"].get<long long>());
                        }
                        const auto pct = static_cast<std::uint32_t>(
                            std::clamp(item.value("percentComplete", 100.0), 0.0, 100.0));
                        update_achievement(id, pct);
                    }
                }
            } catch (const std::exception &) {
            }
            return json_reply(nlohmann::json::object());
        }
        nlohmann::json list = nlohmann::json::array();
        for (const auto &entry : current_title_achievements()) {
            list.push_back(
                {{"id", entry.id},
                 {"serviceConfigId", "00000000-0000-0000-0000-000000000000"},
                 {"name", entry.name},
                 {"progressState", entry.unlocked           ? "Achieved"
                                   : entry.percent_complete ? "InProgress"
                                                            : "NotStarted"},
                 {"progression",
                  {{"requirements",
                    nlohmann::json::array({{{"id", "1"},
                                            {"current", std::to_string(entry.percent_complete)},
                                            {"target", "100"}}})},
                   {"timeUnlocked",
                    entry.unlocked ? entry.unlocked_at : "0001-01-01T00:00:00.0000000Z"}}},
                 {"description", entry.description},
                 {"lockedDescription", entry.description},
                 {"isSecret", false},
                 {"achievementType", "Persistent"},
                 {"participationType", "Individual"},
                 {"rewards", nlohmann::json::array({{{"name", ""},
                                                     {"description", ""},
                                                     {"value", std::to_string(entry.gamerscore)},
                                                     {"type", "Gamerscore"},
                                                     {"valueType", "Int"}}})}});
        }
        return json_reply(
            {{"achievements", std::move(list)},
             {"pagingInfo", {{"continuationToken", nullptr}, {"totalRecords", list.size()}}}});
    }

    if (low_host.starts_with("profile.")) {
        static constexpr const char *reps[] = {"GoodPlayer", "FairPlayer", "NeedsWork", "AvoidMe"};
        const char *const rep = reps[std::min(settings.reputation, 3u)];
        const char *const tier = settings.account_tier == 0 ? "Gold" : "Silver";
        nlohmann::json settings_arr = nlohmann::json::array({
            {{"id", "Gamertag"}, {"value", gamertag}},
            {{"id", "ModernGamertag"}, {"value", gamertag}},
            {{"id", "ModernGamertagSuffix"}, {"value", ""}},
            {{"id", "UniqueModernGamertag"}, {"value", gamertag}},
            {{"id", "AppDisplayName"}, {"value", gamertag}},
            {{"id", "GameDisplayName"}, {"value", gamertag}},
            {{"id", "Gamerscore"}, {"value", std::to_string(settings.gamerscore)}},
            {{"id", "AccountTier"}, {"value", tier}},
            {{"id", "XboxOneRep"}, {"value", rep}},
            {{"id", "GameDisplayPicRaw"}, {"value", "http://images-eds.xboxlive.com/image?url=0"}},
            {{"id", "AppDisplayPicRaw"}, {"value", "http://images-eds.xboxlive.com/image?url=0"}},
            {{"id", "PreferredColor"}, {"value", ""}},
            {{"id", "RealName"}, {"value", ""}},
            {{"id", "Bio"}, {"value", ""}},
            {{"id", "Location"}, {"value", ""}},
            {{"id", "TenureLevel"}, {"value", "1"}},
        });
        return json_reply(
            {{"profileUsers", nlohmann::json::array({{{"id", xuid},
                                                      {"hostId", xuid},
                                                      {"isSponsoredUser", false},
                                                      {"settings", std::move(settings_arr)}}})}});
    }

    if (low_host.starts_with("social.") || low_host.starts_with("peoplehub."))
        return json_reply({{"people", nlohmann::json::array()}, {"totalCount", 0}});

    if (low_host.starts_with("userpresence.")) {
        const auto title_dec =
            settings.title_id.empty()
                ? "0"
                : std::to_string(std::strtoull(settings.title_id.c_str(), nullptr, 16));
        return json_reply(
            {{"xuid", xuid},
             {"state", "Online"},
             {"devices", nlohmann::json::array(
                             {{{"type", "XboxOne"},
                               {"titles", nlohmann::json::array({{{"id", title_dec},
                                                                  {"name", "Game"},
                                                                  {"placement", "Full"},
                                                                  {"state", "Active"}}})}}})}});
    }

    if (low_host.starts_with("privacy.")) {
        if (low_path.find("batch") != std::string::npos) {
            nlohmann::json responses = nlohmann::json::array();
            try {
                const std::string_view text(reinterpret_cast<const char *>(request_body.data()),
                                            request_body.size());
                const auto req = nlohmann::json::parse(text);
                const std::size_t perm_count =
                    req.contains("permissions") && req["permissions"].is_array()
                        ? req["permissions"].size()
                        : 1;
                nlohmann::json perms = nlohmann::json::array();
                for (std::size_t i = 0; i < perm_count; ++i)
                    perms.push_back({{"isAllowed", true}, {"reasons", nlohmann::json::array()}});
                if (req.contains("users") && req["users"].is_array())
                    for (const auto &u : req["users"])
                        responses.push_back({{"user", u}, {"permissions", perms}});
            } catch (const std::exception &) {
            }
            return json_reply({{"responses", std::move(responses)}});
        }
        return json_reply({{"isAllowed", true}, {"reasons", nlohmann::json::array()}});
    }

    if (low_host.starts_with("titlestorage.")) {
        const auto file = title_storage_blob_path(path);
        std::error_code error;
        if (verb == "put" || verb == "post") {
            std::filesystem::create_directories(file.parent_path(), error);
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            if (!request_body.empty())
                out.write(reinterpret_cast<const char *>(request_body.data()),
                          static_cast<std::streamsize>(request_body.size()));
            return json_reply(nlohmann::json::object());
        }
        if (verb == "delete") {
            std::filesystem::remove(file, error);
            return json_reply(nlohmann::json::object());
        }
        const bool blob_query = low_path.find(",binary") != std::string::npos ||
                                low_path.find(",json") != std::string::npos ||
                                low_path.find(",config") != std::string::npos;
        if (blob_query) {
            if (std::filesystem::is_regular_file(file, error)) {
                std::ifstream in(file, std::ios::binary);
                std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(in)),
                                               std::istreambuf_iterator<char>());
                const bool binary = low_path.find(",binary") != std::string::npos;
                return {200, L"OK",
                        binary ? "application/octet-stream" : "application/json; charset=utf-8",
                        std::move(data)};
            }
            return json_reply({{"code", 404}, {"description", "Blob not found"}}, 404,
                              L"Not Found");
        }
        return json_reply({{"blobs", nlohmann::json::array()},
                           {"pagingInfo", {{"totalItems", 0}, {"continuationToken", nullptr}}},
                           {"totalBytes", 0},
                           {"quotaBytes", 268435456}});
    }

    if (low_host.starts_with("leaderboards."))
        return json_reply({{"leaderboardInfo",
                            {{"totalCount", 0},
                             {"columnDefinition", {{"statName", "Score"}, {"type", "Integer"}}}}},
                           {"userList", nlohmann::json::array()}});

    if (low_host.starts_with("userstats.") || low_host.starts_with("statsread.") ||
        low_host.starts_with("statswrite."))
        return json_reply({{"groups", nlohmann::json::array()},
                           {"statlistscollection",
                            nlohmann::json::array({{{"arrangebyfield", "xuid"},
                                                    {"arrangebyfieldid", xuid},
                                                    {"stats", nlohmann::json::array()}}})}});

    if (low_host.starts_with("titlehub."))
        return json_reply({{"xuid", xuid}, {"titles", nlohmann::json::array()}});

    if (low_host.starts_with("sessiondirectory."))
        return json_reply(
            {{"results", nlohmann::json::array()},
             {"members", nlohmann::json::object()},
             {"properties",
              {{"system", nlohmann::json::object()}, {"custom", nlohmann::json::object()}}},
             {"constants",
              {{"system", nlohmann::json::object()}, {"custom", nlohmann::json::object()}}},
             {"servers", nlohmann::json::object()}});

    return json_reply({{"status", "OK"}, {"data", nlohmann::json::object()}});
}

// --- IXMLHTTPRequest2 / IXMLHTTPRequest3 wrapper for Durango XSAPI (microsoft.xbox.services.dll)
// ---
class XboxLiveXmlHttp final : public IXMLHTTPRequest3 {
  public:
    XboxLiveXmlHttp() = default;
    ~XboxLiveXmlHttp() {
        if (callback_)
            callback_->Release();
        if (custom_stream_)
            custom_stream_->Release();
        if (host_xhr_)
            host_xhr_->Release();
    }

    STDMETHODIMP QueryInterface(REFIID iid, void **object) override {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IXMLHTTPRequest2) ||
            iid == __uuidof(IXMLHTTPRequest3)) {
            *object = static_cast<IXMLHTTPRequest3 *>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --refs_;
        if (!left)
            delete this;
        return left;
    }

    STDMETHODIMP Open(const WCHAR *method, const WCHAR *url, IXMLHTTPRequest2Callback *callback,
                      const WCHAR *user, const WCHAR *password, const WCHAR *proxy_user,
                      const WCHAR *proxy_password) override {
        const std::lock_guard lock(mutex_);
        method_ = method ? utf8_from_wide(method) : "GET";
        url_ = url ? url : L"";
        if (callback_)
            callback_->Release();
        callback_ = callback;
        if (callback_)
            callback_->AddRef();
        const auto mode = effective_network_mode();
        const auto parsed = split_url(url_);
        intercept_ = mode == NetworkMode::offline ||
                     (mode == NetworkMode::xbox_live && is_xbox_live_host(parsed.host));
        if (!intercept_) {
            if (!ensure_host())
                return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
            return host_xhr_->Open(method, url, callback, user, password, proxy_user,
                                   proxy_password);
        }
        return S_OK;
    }

    STDMETHODIMP Send(ISequentialStream *body_stream, ULONGLONG body_size) override {
        std::string method;
        std::wstring url;
        IXMLHTTPRequest2Callback *cb = nullptr;
        bool intercept = false;
        {
            const std::lock_guard lock(mutex_);
            intercept = intercept_;
            if (!intercept)
                return host_xhr_ ? host_xhr_->Send(body_stream, body_size) : E_UNEXPECTED;
            method = method_;
            url = url_;
            cb = callback_;
            if (cb)
                cb->AddRef();
        }
        std::vector<std::uint8_t> body;
        if (body_stream && body_size > 0 && body_size < (16ull << 20)) {
            body.resize(static_cast<std::size_t>(body_size));
            std::size_t offset = 0;
            while (offset < body.size()) {
                ULONG read_now = 0;
                const auto to_read = static_cast<ULONG>(body.size() - offset);
                if (FAILED(body_stream->Read(body.data() + offset, to_read, &read_now)) ||
                    !read_now)
                    break;
                offset += read_now;
            }
            body.resize(offset);
        }
        AddRef();
        std::thread([this, cb, method = std::move(method), url = std::move(url),
                     body = std::move(body)]() mutable {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (cb && !aborted_.load()) {
                if (effective_network_mode() == NetworkMode::offline) {
                    cb->OnError(this, HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));
                } else {
                    const auto parsed = split_url(url);
                    auto reply = xbox_live_service(method, parsed.host, parsed.path, body);
                    ISequentialStream *custom = nullptr;
                    {
                        const std::lock_guard lock(mutex_);
                        response_content_type_ = wide_from_utf8(reply.content_type);
                        response_content_length_ = std::to_wstring(reply.body.size());
                        response_headers_ = L"Content-Type: " + response_content_type_ +
                                            L"\r\nContent-Length: " + response_content_length_ +
                                            L"\r\nETag: \"1\"\r\n\r\n";
                        custom = custom_stream_;
                        if (custom)
                            custom->AddRef();
                    }
                    cb->OnHeadersAvailable(this, reply.status, reply.status_text.c_str());
                    if (custom) {
                        if (!aborted_.load() && !reply.body.empty()) {
                            ULONG written = 0;
                            custom->Write(reply.body.data(), static_cast<ULONG>(reply.body.size()),
                                          &written);
                            cb->OnDataAvailable(this, custom);
                        }
                        if (!aborted_.load())
                            cb->OnResponseReceived(this, custom);
                        custom->Release();
                    } else {
                        IStream *stream = nullptr;
                        HGLOBAL mem =
                            GlobalAlloc(GMEM_MOVEABLE, std::max<std::size_t>(1, reply.body.size()));
                        if (mem) {
                            if (!reply.body.empty()) {
                                void *ptr = GlobalLock(mem);
                                if (ptr) {
                                    std::memcpy(ptr, reply.body.data(), reply.body.size());
                                    GlobalUnlock(mem);
                                }
                            }
                            CreateStreamOnHGlobal(mem, TRUE, &stream);
                            if (stream && reply.body.empty()) {
                                ULARGE_INTEGER zero{};
                                stream->SetSize(zero);
                            }
                        }
                        if (!aborted_.load() && stream && !reply.body.empty()) {
                            LARGE_INTEGER start{};
                            stream->Seek(start, STREAM_SEEK_SET, nullptr);
                            cb->OnDataAvailable(this, stream);
                        }
                        if (!aborted_.load()) {
                            if (stream) {
                                LARGE_INTEGER start{};
                                stream->Seek(start, STREAM_SEEK_SET, nullptr);
                            }
                            cb->OnResponseReceived(this, stream);
                        }
                        if (stream)
                            stream->Release();
                    }
                }
            }
            if (cb)
                cb->Release();
            Release();
            CoUninitialize();
        }).detach();
        return S_OK;
    }

    STDMETHODIMP Abort() override {
        aborted_ = true;
        const std::lock_guard lock(mutex_);
        return !intercept_ && host_xhr_ ? host_xhr_->Abort() : S_OK;
    }
    STDMETHODIMP SetCookie(const XHR_COOKIE *cookie, DWORD *state) override {
        const std::lock_guard lock(mutex_);
        if (!intercept_ && ensure_host())
            return host_xhr_->SetCookie(cookie, state);
        if (state)
            *state = 1;
        return S_OK;
    }
    STDMETHODIMP GetCookie(const WCHAR *, const WCHAR *, DWORD, DWORD *count,
                           XHR_COOKIE **cookies) override {
        if (count)
            *count = 0;
        if (cookies)
            *cookies = nullptr;
        return S_OK;
    }
    STDMETHODIMP SetProperty(XHR_PROPERTY prop, ULONGLONG value) override {
        const std::lock_guard lock(mutex_);
        properties_.emplace_back(prop, value);
        if (host_xhr_)
            return host_xhr_->SetProperty(prop, value);
        return S_OK;
    }
    STDMETHODIMP SetCustomResponseStream(ISequentialStream *stream) override {
        const std::lock_guard lock(mutex_);
        if (custom_stream_)
            custom_stream_->Release();
        custom_stream_ = stream;
        if (custom_stream_)
            custom_stream_->AddRef();
        if (!intercept_ && host_xhr_)
            return host_xhr_->SetCustomResponseStream(stream);
        return S_OK;
    }
    STDMETHODIMP SetRequestHeader(const WCHAR *header, const WCHAR *value) override {
        const std::lock_guard lock(mutex_);
        if (header && value)
            request_headers_.emplace_back(header, value);
        if (!intercept_ && host_xhr_)
            return host_xhr_->SetRequestHeader(header, value);
        return S_OK;
    }
    STDMETHODIMP GetResponseHeader(const WCHAR *header, WCHAR **value) override {
        if (!value)
            return E_POINTER;
        *value = nullptr;
        const std::lock_guard lock(mutex_);
        if (!intercept_ && host_xhr_)
            return host_xhr_->GetResponseHeader(header, value);
        if (!header)
            return E_INVALIDARG;
        const auto name = lower_ascii(utf8_from_wide(header));
        std::wstring found;
        if (name == "content-type")
            found = response_content_type_;
        else if (name == "content-length")
            found = response_content_length_;
        else if (name == "etag")
            found = L"\"1\"";
        else
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        const auto bytes = (found.size() + 1) * sizeof(WCHAR);
        auto *const buf = static_cast<WCHAR *>(CoTaskMemAlloc(bytes));
        if (!buf)
            return E_OUTOFMEMORY;
        std::memcpy(buf, found.c_str(), bytes);
        *value = buf;
        return S_OK;
    }
    STDMETHODIMP GetAllResponseHeaders(WCHAR **headers) override {
        if (!headers)
            return E_POINTER;
        const std::lock_guard lock(mutex_);
        if (!intercept_ && host_xhr_)
            return host_xhr_->GetAllResponseHeaders(headers);
        const auto bytes = (response_headers_.size() + 1) * sizeof(WCHAR);
        auto *const buf = static_cast<WCHAR *>(CoTaskMemAlloc(bytes));
        if (!buf)
            return E_OUTOFMEMORY;
        std::memcpy(buf, response_headers_.c_str(), bytes);
        *headers = buf;
        return S_OK;
    }
    STDMETHODIMP SetClientCertificate(DWORD, const BYTE *, const WCHAR *) override { return S_OK; }

  private:
    bool ensure_host() {
        if (host_xhr_)
            return true;
        static constexpr GUID clsid_xhr{
            0x88d96a09, 0xf192, 0x11d4, {0xa6, 0x5f, 0x00, 0x40, 0x96, 0x32, 0x51, 0xe5}};
        if (FAILED(CoCreateInstance(clsid_xhr, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&host_xhr_))))
            return false;
        for (const auto &[prop, val] : properties_)
            host_xhr_->SetProperty(prop, val);
        for (const auto &[h, v] : request_headers_)
            host_xhr_->SetRequestHeader(h.c_str(), v.c_str());
        return true;
    }

    std::atomic<ULONG> refs_{1};
    std::atomic<bool> aborted_{false};
    std::mutex mutex_;
    IXMLHTTPRequest2 *host_xhr_ = nullptr;
    IXMLHTTPRequest2Callback *callback_ = nullptr;
    ISequentialStream *custom_stream_ = nullptr;
    bool intercept_ = true;
    std::string method_ = "GET";
    std::wstring url_;
    std::wstring response_content_type_ = L"application/json; charset=utf-8";
    std::wstring response_content_length_ = L"2";
    std::wstring response_headers_ = L"Content-Type: application/json\r\n\r\n";
    std::vector<std::pair<XHR_PROPERTY, ULONGLONG>> properties_;
    std::vector<std::pair<std::wstring, std::wstring>> request_headers_;
};

// --- WinHTTP interception for GDK libHttpClient / XCurl & offline mode ---
HMODULE host_winhttp_module() {
    static const HMODULE mod =
        LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod;
}
template <class Fn> Fn host_winhttp(const char *name) {
    const auto mod = host_winhttp_module();
    return mod ? reinterpret_cast<Fn>(GetProcAddress(mod, name)) : nullptr;
}

struct FakeSession {
    HINTERNET host_session = nullptr;
    bool async = false;
    WINHTTP_STATUS_CALLBACK callback = nullptr;
};
struct FakeConnection {
    FakeSession *session = nullptr;
    std::string host;
    INTERNET_PORT port = 443;
};
struct FakeRequest {
    FakeConnection *connection = nullptr;
    std::string method;
    std::string path;
    WINHTTP_STATUS_CALLBACK callback = nullptr;
    DWORD_PTR context = 0;
    std::vector<std::uint8_t> req_body;
    HttpReply reply{};
    std::size_t read_offset = 0;
    bool async = false;
};

std::mutex winhttp_mutex;
std::set<FakeSession *> fake_sessions;
std::set<FakeConnection *> fake_connections;
std::set<FakeRequest *> fake_requests;

void said_offline_once() {
    static const bool said = [] {
        std::fprintf(stderr, "[Runtime] network offline: the title's network calls are refused\n");
        std::fflush(stderr);
        return true;
    }();
    static_cast<void>(said);
}

HINTERNET WINAPI winhttp_open(LPCWSTR agent, DWORD access_type, LPCWSTR proxy, LPCWSTR bypass,
                              DWORD flags) {
    if (effective_network_mode() == NetworkMode::offline) {
        said_offline_once();
        SetLastError(winhttp_cannot_connect);
        return nullptr;
    }
    static const auto real = host_winhttp<decltype(&WinHttpOpen)>("WinHttpOpen");
    HINTERNET host = real ? real(agent, access_type, proxy, bypass, flags) : nullptr;
    auto *const session = new FakeSession{host, (flags & WINHTTP_FLAG_ASYNC) != 0, nullptr};
    const std::lock_guard lock(winhttp_mutex);
    fake_sessions.insert(session);
    return session;
}

HINTERNET WINAPI winhttp_connect(HINTERNET session_handle, LPCWSTR server_name, INTERNET_PORT port,
                                 DWORD reserved) {
    if (effective_network_mode() == NetworkMode::offline || !server_name) {
        SetLastError(winhttp_cannot_connect);
        return nullptr;
    }
    const auto host = utf8_from_wide(server_name);
    FakeSession *session = nullptr;
    {
        const std::lock_guard lock(winhttp_mutex);
        auto *cand = static_cast<FakeSession *>(session_handle);
        if (fake_sessions.contains(cand))
            session = cand;
    }
    if (session && effective_network_mode() == NetworkMode::xbox_live && is_xbox_live_host(host)) {
        auto *const conn = new FakeConnection{session, host, port};
        const std::lock_guard lock(winhttp_mutex);
        fake_connections.insert(conn);
        return conn;
    }
    static const auto real = host_winhttp<decltype(&WinHttpConnect)>("WinHttpConnect");
    HINTERNET target = session ? session->host_session : session_handle;
    return real && target ? real(target, server_name, port, reserved) : nullptr;
}

HINTERNET WINAPI winhttp_open_request(HINTERNET connect_handle, LPCWSTR verb, LPCWSTR object_name,
                                      LPCWSTR version, LPCWSTR referrer, LPCWSTR *accept_types,
                                      DWORD flags) {
    FakeConnection *conn = nullptr;
    {
        const std::lock_guard lock(winhttp_mutex);
        auto *cand = static_cast<FakeConnection *>(connect_handle);
        if (fake_connections.contains(cand))
            conn = cand;
    }
    if (conn) {
        auto *const req = new FakeRequest{};
        req->connection = conn;
        req->method = verb && *verb ? utf8_from_wide(verb) : "GET";
        req->path = object_name && *object_name ? utf8_from_wide(object_name) : "/";
        req->callback = conn->session ? conn->session->callback : nullptr;
        req->async = conn->session ? conn->session->async : false;
        const std::lock_guard lock(winhttp_mutex);
        fake_requests.insert(req);
        return req;
    }
    static const auto real = host_winhttp<decltype(&WinHttpOpenRequest)>("WinHttpOpenRequest");
    return real ? real(connect_handle, verb, object_name, version, referrer, accept_types, flags)
                : nullptr;
}

WINHTTP_STATUS_CALLBACK WINAPI winhttp_set_status_callback(HINTERNET handle,
                                                           WINHTTP_STATUS_CALLBACK callback,
                                                           DWORD notification_flags,
                                                           DWORD_PTR reserved) {
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *s = static_cast<FakeSession *>(handle); fake_sessions.contains(s)) {
            const auto prev = s->callback;
            s->callback = callback;
            if (s->host_session) {
                static const auto real =
                    host_winhttp<decltype(&WinHttpSetStatusCallback)>("WinHttpSetStatusCallback");
                if (real)
                    real(s->host_session, callback, notification_flags, reserved);
            }
            return prev;
        }
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            const auto prev = r->callback;
            r->callback = callback;
            return prev;
        }
    }
    static const auto real =
        host_winhttp<decltype(&WinHttpSetStatusCallback)>("WinHttpSetStatusCallback");
    return real ? real(handle, callback, notification_flags, reserved) : nullptr;
}

BOOL WINAPI winhttp_set_option(HINTERNET handle, DWORD option, LPVOID buffer, DWORD length) {
    HINTERNET real_handle = handle;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *s = static_cast<FakeSession *>(handle); fake_sessions.contains(s))
            real_handle = s->host_session;
        else if (fake_connections.contains(static_cast<FakeConnection *>(handle)))
            return TRUE;
        else if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            if (option == WINHTTP_OPTION_CONTEXT_VALUE && buffer && length >= sizeof(DWORD_PTR))
                std::memcpy(&r->context, buffer, sizeof(DWORD_PTR));
            return TRUE;
        }
    }
    static const auto real = host_winhttp<decltype(&WinHttpSetOption)>("WinHttpSetOption");
    return real && real_handle ? real(real_handle, option, buffer, length) : TRUE;
}

BOOL WINAPI winhttp_query_option(HINTERNET handle, DWORD option, LPVOID buffer, LPDWORD length) {
    HINTERNET real_handle = handle;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *s = static_cast<FakeSession *>(handle); fake_sessions.contains(s))
            real_handle = s->host_session;
        else if (fake_connections.contains(static_cast<FakeConnection *>(handle)) ||
                 fake_requests.contains(static_cast<FakeRequest *>(handle))) {
            SetLastError(ERROR_WINHTTP_INCORRECT_HANDLE_TYPE);
            return FALSE;
        }
    }
    static const auto real = host_winhttp<decltype(&WinHttpQueryOption)>("WinHttpQueryOption");
    return real && real_handle ? real(real_handle, option, buffer, length) : FALSE;
}

BOOL WINAPI winhttp_set_timeouts(HINTERNET handle, int resolve, int connect, int send,
                                 int receive) {
    HINTERNET real_handle = handle;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *s = static_cast<FakeSession *>(handle); fake_sessions.contains(s))
            real_handle = s->host_session;
        else if (fake_connections.contains(static_cast<FakeConnection *>(handle)) ||
                 fake_requests.contains(static_cast<FakeRequest *>(handle)))
            return TRUE;
    }
    static const auto real = host_winhttp<decltype(&WinHttpSetTimeouts)>("WinHttpSetTimeouts");
    return real && real_handle ? real(real_handle, resolve, connect, send, receive) : TRUE;
}

BOOL WINAPI winhttp_add_request_headers(HINTERNET handle, LPCWSTR headers, DWORD length,
                                        DWORD modifiers) {
    {
        const std::lock_guard lock(winhttp_mutex);
        if (fake_requests.contains(static_cast<FakeRequest *>(handle)))
            return TRUE;
    }
    static const auto real =
        host_winhttp<decltype(&WinHttpAddRequestHeaders)>("WinHttpAddRequestHeaders");
    return real ? real(handle, headers, length, modifiers) : FALSE;
}

BOOL WINAPI winhttp_send_request(HINTERNET handle, LPCWSTR headers, DWORD headers_length,
                                 LPVOID optional, DWORD optional_length, DWORD total_length,
                                 DWORD_PTR context) {
    WINHTTP_STATUS_CALLBACK cb = nullptr;
    DWORD_PTR cb_ctx = 0;
    bool is_fake = false, async = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            r->req_body.clear();
            if (optional && optional_length)
                r->req_body.assign(static_cast<const std::uint8_t *>(optional),
                                   static_cast<const std::uint8_t *>(optional) + optional_length);
            if (context)
                r->context = context;
            cb = r->callback;
            cb_ctx = r->context;
            async = r->async && cb != nullptr;
        }
    }
    if (is_fake) {
        if (async) {
            std::thread([handle, cb, cb_ctx] {
                cb(handle, cb_ctx, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, nullptr, 0);
            }).detach();
        }
        return TRUE;
    }
    static const auto real = host_winhttp<decltype(&WinHttpSendRequest)>("WinHttpSendRequest");
    return real ? real(handle, headers, headers_length, optional, optional_length, total_length,
                       context)
                : FALSE;
}

BOOL WINAPI winhttp_write_data(HINTERNET handle, LPCVOID buffer, DWORD to_write,
                               LPDWORD bytes_written) {
    WINHTTP_STATUS_CALLBACK cb = nullptr;
    DWORD_PTR cb_ctx = 0;
    bool is_fake = false, async = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            if (buffer && to_write)
                r->req_body.insert(r->req_body.end(), static_cast<const std::uint8_t *>(buffer),
                                   static_cast<const std::uint8_t *>(buffer) + to_write);
            cb = r->callback;
            cb_ctx = r->context;
            async = r->async && cb != nullptr;
        }
    }
    if (is_fake) {
        if (bytes_written)
            *bytes_written = to_write;
        if (async) {
            std::thread([handle, cb, cb_ctx, to_write] {
                DWORD written = to_write;
                cb(handle, cb_ctx, WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, &written,
                   sizeof(written));
            }).detach();
        }
        return TRUE;
    }
    static const auto real = host_winhttp<decltype(&WinHttpWriteData)>("WinHttpWriteData");
    return real ? real(handle, buffer, to_write, bytes_written) : FALSE;
}

BOOL WINAPI winhttp_receive_response(HINTERNET handle, LPVOID reserved) {
    WINHTTP_STATUS_CALLBACK cb = nullptr;
    DWORD_PTR cb_ctx = 0;
    bool is_fake = false, async = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            r->reply = xbox_live_service(r->method, r->connection->host, r->path, r->req_body);
            r->read_offset = 0;
            cb = r->callback;
            cb_ctx = r->context;
            async = r->async && cb != nullptr;
        }
    }
    if (is_fake) {
        if (async) {
            std::thread([handle, cb, cb_ctx] {
                cb(handle, cb_ctx, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, nullptr, 0);
            }).detach();
        }
        return TRUE;
    }
    static const auto real =
        host_winhttp<decltype(&WinHttpReceiveResponse)>("WinHttpReceiveResponse");
    return real ? real(handle, reserved) : FALSE;
}

BOOL WINAPI winhttp_query_headers(HINTERNET handle, DWORD info_level, LPCWSTR name, LPVOID buffer,
                                  LPDWORD buffer_length, LPDWORD index) {
    HttpReply reply;
    bool is_fake = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            reply = r->reply;
        }
    }
    if (is_fake) {
        if (!buffer_length) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const DWORD query = info_level & 0xffff;
        if (info_level & WINHTTP_QUERY_FLAG_NUMBER) {
            DWORD val = query == WINHTTP_QUERY_STATUS_CODE ? reply.status
                        : query == WINHTTP_QUERY_CONTENT_LENGTH
                            ? static_cast<DWORD>(reply.body.size())
                            : 0;
            if (!buffer || *buffer_length < sizeof(DWORD)) {
                *buffer_length = sizeof(DWORD);
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return FALSE;
            }
            std::memcpy(buffer, &val, sizeof(DWORD));
            *buffer_length = sizeof(DWORD);
            return TRUE;
        }
        std::wstring text;
        if (query == WINHTTP_QUERY_STATUS_CODE)
            text = std::to_wstring(reply.status);
        else if (query == WINHTTP_QUERY_STATUS_TEXT)
            text = reply.status_text;
        else if (query == WINHTTP_QUERY_CONTENT_TYPE)
            text = wide_from_utf8(reply.content_type);
        else if (query == WINHTTP_QUERY_CONTENT_LENGTH)
            text = std::to_wstring(reply.body.size());
        else if (query == WINHTTP_QUERY_RAW_HEADERS_CRLF || query == WINHTTP_QUERY_RAW_HEADERS)
            text = L"HTTP/1.1 " + std::to_wstring(reply.status) + L" " + reply.status_text +
                   L"\r\nContent-Type: " + wide_from_utf8(reply.content_type) +
                   L"\r\nContent-Length: " + std::to_wstring(reply.body.size()) + L"\r\n\r\n";
        else {
            SetLastError(ERROR_WINHTTP_HEADER_NOT_FOUND);
            return FALSE;
        }
        const DWORD needed = static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t));
        if (!buffer || *buffer_length < needed) {
            *buffer_length = needed;
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        std::memcpy(buffer, text.c_str(), needed);
        *buffer_length = needed - sizeof(wchar_t);
        return TRUE;
    }
    static const auto real = host_winhttp<decltype(&WinHttpQueryHeaders)>("WinHttpQueryHeaders");
    return real ? real(handle, info_level, name, buffer, buffer_length, index) : FALSE;
}

BOOL WINAPI winhttp_query_data_available(HINTERNET handle, LPDWORD number_of_bytes) {
    WINHTTP_STATUS_CALLBACK cb = nullptr;
    DWORD_PTR cb_ctx = 0;
    DWORD avail = 0;
    bool is_fake = false, async = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            avail = static_cast<DWORD>(r->reply.body.size() -
                                       std::min(r->read_offset, r->reply.body.size()));
            cb = r->callback;
            cb_ctx = r->context;
            async = r->async && cb != nullptr;
        }
    }
    if (is_fake) {
        if (number_of_bytes)
            *number_of_bytes = avail;
        if (async) {
            std::thread([handle, cb, cb_ctx, avail] {
                DWORD bytes = avail;
                cb(handle, cb_ctx, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, &bytes, sizeof(bytes));
            }).detach();
        }
        return TRUE;
    }
    static const auto real =
        host_winhttp<decltype(&WinHttpQueryDataAvailable)>("WinHttpQueryDataAvailable");
    return real ? real(handle, number_of_bytes) : FALSE;
}

BOOL WINAPI winhttp_read_data(HINTERNET handle, LPVOID buffer, DWORD to_read, LPDWORD bytes_read) {
    WINHTTP_STATUS_CALLBACK cb = nullptr;
    DWORD_PTR cb_ctx = 0;
    DWORD copied = 0;
    bool is_fake = false, async = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.contains(r)) {
            is_fake = true;
            const std::size_t rem =
                r->reply.body.size() - std::min(r->read_offset, r->reply.body.size());
            copied = static_cast<DWORD>(std::min<std::size_t>(to_read, rem));
            if (copied && buffer)
                std::memcpy(buffer, r->reply.body.data() + r->read_offset, copied);
            r->read_offset += copied;
            cb = r->callback;
            cb_ctx = r->context;
            async = r->async && cb != nullptr;
        }
    }
    if (is_fake) {
        if (bytes_read)
            *bytes_read = copied;
        if (async) {
            std::thread([handle, cb, cb_ctx, buffer, copied] {
                cb(handle, cb_ctx, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, buffer, copied);
            }).detach();
        }
        return TRUE;
    }
    static const auto real = host_winhttp<decltype(&WinHttpReadData)>("WinHttpReadData");
    return real ? real(handle, buffer, to_read, bytes_read) : FALSE;
}

BOOL WINAPI winhttp_close_handle(HINTERNET handle) {
    HINTERNET real_handle = nullptr;
    bool was_fake = false;
    {
        const std::lock_guard lock(winhttp_mutex);
        if (auto *r = static_cast<FakeRequest *>(handle); fake_requests.erase(r)) {
            delete r;
            was_fake = true;
        } else if (auto *c = static_cast<FakeConnection *>(handle); fake_connections.erase(c)) {
            delete c;
            was_fake = true;
        } else if (auto *s = static_cast<FakeSession *>(handle); fake_sessions.erase(s)) {
            real_handle = s->host_session;
            delete s;
            was_fake = true;
        }
    }
    static const auto real = host_winhttp<decltype(&WinHttpCloseHandle)>("WinHttpCloseHandle");
    if (was_fake)
        return real_handle && real ? real(real_handle) : TRUE;
    return real ? real(handle) : TRUE;
}

// With no connection a title still gets its sockets, as Winsock gives them on a machine
// with the cable out: Forza Horizon 4 hands the socket to a thread pool at once and falls
// over the null it gets for an invalid one. What fails is everything that would send.
int unreachable() {
    said_offline_once();
    WSASetLastError(WSAENETUNREACH);
    return SOCKET_ERROR;
}
int WINAPI wrap_connect(SOCKET socket, const sockaddr *name, int length) {
    if (effective_network_mode() == NetworkMode::offline)
        return unreachable();
    return ::connect(socket, name, length);
}
int WINAPI wrap_wsa_connect(SOCKET socket, const sockaddr *name, int length, LPWSABUF caller,
                            LPWSABUF callee, LPQOS socket_qos, LPQOS group_qos) {
    if (effective_network_mode() == NetworkMode::offline)
        return unreachable();
    return ::WSAConnect(socket, name, length, caller, callee, socket_qos, group_qos);
}
int WINAPI wrap_sendto(SOCKET socket, const char *data, int size, int flags, const sockaddr *to,
                       int to_length) {
    if (effective_network_mode() == NetworkMode::offline)
        return unreachable();
    return ::sendto(socket, data, size, flags, to, to_length);
}
int WINAPI wrap_wsa_send_to(SOCKET socket, LPWSABUF buffers, DWORD count, LPDWORD sent, DWORD flags,
                            const sockaddr *to, int to_length, LPWSAOVERLAPPED overlapped,
                            LPWSAOVERLAPPED_COMPLETION_ROUTINE routine) {
    if (effective_network_mode() == NetworkMode::offline)
        return unreachable();
    return ::WSASendTo(socket, buffers, count, sent, flags, to, to_length, overlapped, routine);
}

hostent *WINAPI wrap_gethostbyname(const char *name) {
    if (effective_network_mode() == NetworkMode::offline) {
        WSASetLastError(WSAHOST_NOT_FOUND);
        return nullptr;
    }
    static const auto real = reinterpret_cast<decltype(&gethostbyname)>(
        detail::host_export("ws2_32.dll", "gethostbyname"));
    return real ? real(name) : nullptr;
}

int WINAPI wrap_getaddrinfo(const char *node, const char *service, const void *hints,
                            void **result) {
    if (effective_network_mode() == NetworkMode::offline) {
        if (result)
            *result = nullptr;
        return WSAHOST_NOT_FOUND;
    }
    using Fn = int(WINAPI *)(const char *, const char *, const void *, void **);
    static const auto real = reinterpret_cast<Fn>(detail::host_export("ws2_32.dll", "getaddrinfo"));
    return real ? real(node, service, hints, result) : WSAHOST_NOT_FOUND;
}

int WINAPI wrap_getaddrinfo_w(const wchar_t *node, const wchar_t *service, const void *hints,
                              void **result) {
    if (effective_network_mode() == NetworkMode::offline) {
        if (result)
            *result = nullptr;
        return WSAHOST_NOT_FOUND;
    }
    using Fn = int(WINAPI *)(const wchar_t *, const wchar_t *, const void *, void **);
    static const auto real =
        reinterpret_cast<Fn>(detail::host_export("ws2_32.dll", "GetAddrInfoW"));
    return real ? real(node, service, hints, result) : WSAHOST_NOT_FOUND;
}
} // namespace

NetworkMode effective_network_mode() {
    if (const auto *const setting = std::getenv("XV_NETWORK")) {
        if (std::strcmp(setting, "0") == 0)
            return NetworkMode::offline;
        if (std::strcmp(setting, "1") == 0)
            return NetworkMode::xbox_live;
        if (std::strcmp(setting, "2") == 0)
            return NetworkMode::local;
    }
    return console_settings().network_mode;
}

bool wrap_xml_http_request(const GUID &class_id, const GUID &iid, void **object) {
    static constexpr GUID clsid_free_threaded_xhr60{
        0x88d96a09, 0xf192, 0x11d4, {0xa6, 0x5f, 0x00, 0x40, 0x96, 0x32, 0x51, 0xe5}};
    if (class_id != clsid_free_threaded_xhr60)
        return false;
    const auto mode = effective_network_mode();
    if (mode == NetworkMode::local)
        return false;
    auto *const xhr = new XboxLiveXmlHttp();
    const HRESULT hr = xhr->QueryInterface(iid, object);
    xhr->Release();
    return SUCCEEDED(hr);
}

void install_network(Registry &registry) {
    const auto erase = [](auto *function) { return reinterpret_cast<void *>(function); };
    registry.add("winhttp.dll", "WinHttpOpen", erase(&winhttp_open));
    registry.add("winhttp.dll", "WinHttpConnect", erase(&winhttp_connect));
    registry.add("winhttp.dll", "WinHttpOpenRequest", erase(&winhttp_open_request));
    registry.add("winhttp.dll", "WinHttpSetStatusCallback", erase(&winhttp_set_status_callback));
    registry.add("winhttp.dll", "WinHttpSetOption", erase(&winhttp_set_option));
    registry.add("winhttp.dll", "WinHttpQueryOption", erase(&winhttp_query_option));
    registry.add("winhttp.dll", "WinHttpSetTimeouts", erase(&winhttp_set_timeouts));
    registry.add("winhttp.dll", "WinHttpAddRequestHeaders", erase(&winhttp_add_request_headers));
    registry.add("winhttp.dll", "WinHttpSendRequest", erase(&winhttp_send_request));
    registry.add("winhttp.dll", "WinHttpWriteData", erase(&winhttp_write_data));
    registry.add("winhttp.dll", "WinHttpReceiveResponse", erase(&winhttp_receive_response));
    registry.add("winhttp.dll", "WinHttpQueryHeaders", erase(&winhttp_query_headers));
    registry.add("winhttp.dll", "WinHttpQueryDataAvailable", erase(&winhttp_query_data_available));
    registry.add("winhttp.dll", "WinHttpReadData", erase(&winhttp_read_data));
    registry.add("winhttp.dll", "WinHttpCloseHandle", erase(&winhttp_close_handle));

    for (const auto *name : {"connect", "#4"})
        registry.add("ws2_32.dll", name, erase(&wrap_connect));
    registry.add("ws2_32.dll", "WSAConnect", erase(&wrap_wsa_connect));
    for (const auto *name : {"sendto", "#20"})
        registry.add("ws2_32.dll", name, erase(&wrap_sendto));
    registry.add("ws2_32.dll", "WSASendTo", erase(&wrap_wsa_send_to));
    for (const auto *name : {"gethostbyname", "#52"})
        registry.add("ws2_32.dll", name, erase(&wrap_gethostbyname));
    registry.add("ws2_32.dll", "getaddrinfo", erase(&wrap_getaddrinfo));
    registry.add("ws2_32.dll", "GetAddrInfoW", erase(&wrap_getaddrinfo_w));
}
} // namespace xv::runtime::modules

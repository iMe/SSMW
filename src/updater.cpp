#include "updater.h"

#include "resource.h"

#include <bcrypt.h>
#include <combaseapi.h>
#include <winhttp.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>

#include <format>
#include <iterator>
#include <vector>

using namespace winrt::Windows::Data::Json;

namespace {

constexpr wchar_t kLatestReleaseUrl[] = L"https://api.github.com/repos/iMe/SSMW/releases/latest";
constexpr wchar_t kAssetName[] = L"SSMW.exe";
constexpr wchar_t kUserAgent[] = L"SSMW/" APP_VERSION_STRING;
constexpr size_t kMaxDownloadBytes = 64 * 1024 * 1024;
constexpr Version kCurrentVersion{APP_VERSION_MAJOR, APP_VERSION_MINOR, APP_VERSION_PATCH};

class InternetHandle {
public:
    explicit InternetHandle(HINTERNET handle) : handle_(handle) {}
    ~InternetHandle() {
        if (handle_) WinHttpCloseHandle(handle_);
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    operator HINTERNET() const { return handle_; }

private:
    HINTERNET handle_;
};

// Fetches an HTTPS address, following redirects. Returns the HTTP status, or 0 with `error` set.
DWORD HttpGet(const std::wstring& url, const wchar_t* accept, std::string& body, std::wstring& error) {
    const auto fail = [&](const wchar_t* what) {
        error = std::format(L"{} (error {}).", what, GetLastError());
        return DWORD{0};
    };

    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        error = L"The download address isn't valid.";
        return 0;
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const std::wstring object(parts.lpszUrlPath, parts.dwUrlPathLength + parts.dwExtraInfoLength);

    const InternetHandle session(WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                             WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return fail(L"Couldn't start a connection");
    WinHttpSetTimeouts(session, 10000, 10000, 15000, 30000);
    const InternetHandle connection(WinHttpConnect(session, host.c_str(), parts.nPort, 0));
    const InternetHandle request(connection ? WinHttpOpenRequest(connection, L"GET", object.c_str(), nullptr,
                                                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                                 WINHTTP_FLAG_SECURE)
                                            : nullptr);
    if (!request) return fail(L"Couldn't connect to GitHub");

    const std::wstring headers = std::wstring(L"Accept: ") + accept;
    if (!WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr))
        return fail(L"Couldn't reach GitHub. Check the internet connection");

    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &size, WINHTTP_NO_HEADER_INDEX))
        return fail(L"GitHub sent an invalid answer");

    body.clear();
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) return fail(L"The download was interrupted");
        if (available == 0) break;
        if (body.size() + available > kMaxDownloadBytes) {
            error = L"The download is larger than expected.";
            return 0;
        }
        const size_t offset = body.size();
        body.resize(offset + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, body.data() + offset, available, &read)) return fail(L"The download was interrupted");
        body.resize(offset + read);
    }
    return status;
}

std::string Sha256Hex(const std::string& data) {
    unsigned char hash[32]{};
    if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                   static_cast<ULONG>(data.size()), hash, sizeof(hash))))
        return {};
    std::string hex;
    for (const unsigned char byte : hash) hex += std::format("{:02x}", byte);
    return hex;
}

std::wstring StringField(const JsonObject& object, const wchar_t* name) {
    if (!object.HasKey(name)) return {};
    const IJsonValue value = object.GetNamedValue(name);
    return value.ValueType() == JsonValueType::String ? std::wstring(value.GetString()) : std::wstring();
}

std::wstring ProgramPath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

// Windows Runtime classes, such as the JSON parser, need a COM apartment. Keep the process-wide
// one alive until the app exits: C++/WinRT caches the classes' factories, and ending the
// apartment after a check would unload their code, so the next check would crash.
void EnsureApartment() {
    static const bool started = [] {
        CO_MTA_USAGE_COOKIE cookie{};
        return SUCCEEDED(CoIncrementMTAUsage(&cookie));
    }();
    (void)started;
}

}  // namespace

std::optional<Version> ParseVersion(std::wstring_view text) {
    if (!text.empty() && (text.front() == L'v' || text.front() == L'V')) text.remove_prefix(1);
    int numbers[3]{};
    for (int i = 0; i < 3; ++i) {
        if (text.empty() || !iswdigit(text.front())) return std::nullopt;
        while (!text.empty() && iswdigit(text.front())) {
            numbers[i] = numbers[i] * 10 + (text.front() - L'0');
            if (numbers[i] > 1000000) return std::nullopt;
            text.remove_prefix(1);
        }
        if (i < 2) {
            if (text.empty() || text.front() != L'.') return std::nullopt;
            text.remove_prefix(1);
        }
    }
    if (!text.empty()) return std::nullopt;  // pre-release suffixes aren't offered as updates
    return Version{numbers[0], numbers[1], numbers[2]};
}

UpdateCheck CheckForUpdate() {
    UpdateCheck check;
    std::string body;
    const DWORD status = HttpGet(kLatestReleaseUrl, L"application/vnd.github+json", body, check.error);
    if (status == 404) {  // the repository has no releases yet
        check.result = UpdateCheck::Result::NoReleases;
        return check;
    }
    if (status != 200) {
        if (status) check.error = std::format(L"GitHub answered with status {}. Try again later.", status);
        return check;
    }

    try {
        EnsureApartment();
        JsonObject release;
        if (!JsonObject::TryParse(winrt::to_hstring(body), release)) {
            check.error = L"GitHub sent an invalid answer.";
            return check;
        }
        const auto version = ParseVersion(StringField(release, L"tag_name"));
        if (!version) {
            check.error = L"The latest release has no valid version number.";
            return check;
        }
        if (*version <= kCurrentVersion) {
            check.result = UpdateCheck::Result::UpToDate;
            return check;
        }

        check.release.version = std::format(L"{}.{}.{}", version->major, version->minor, version->patch);
        std::wstring digest;
        if (release.HasKey(L"assets") && release.GetNamedValue(L"assets").ValueType() == JsonValueType::Array) {
            for (const IJsonValue& value : release.GetNamedArray(L"assets")) {
                if (value.ValueType() != JsonValueType::Object) continue;
                const JsonObject asset = value.GetObject();
                if (StringField(asset, L"name") != kAssetName) continue;
                check.release.downloadUrl = StringField(asset, L"browser_download_url");
                digest = StringField(asset, L"digest");
            }
        }
        if (check.release.downloadUrl.empty()) {
            check.error = std::format(L"Version {} has no {} to download.", check.release.version, kAssetName);
            return check;
        }
        // GitHub publishes a SHA-256 checksum for each release file: "sha256:<64 hex digits>".
        constexpr std::wstring_view prefix = L"sha256:";
        if (!digest.starts_with(prefix) || digest.size() != prefix.size() + 64) {
            check.error = std::format(L"Version {} has no checksum, so it can't be verified.", check.release.version);
            return check;
        }
        for (size_t i = prefix.size(); i < digest.size(); ++i)
            check.release.sha256 += static_cast<char>(towlower(digest[i]));
        check.result = UpdateCheck::Result::UpdateAvailable;
    } catch (const winrt::hresult_error& e) {
        check.error = L"GitHub's answer couldn't be read: " + std::wstring(e.message());
    }
    return check;
}

std::wstring DownloadAndInstall(const Release& release) {
    std::string body;
    std::wstring error;
    const DWORD status = HttpGet(release.downloadUrl, L"application/octet-stream", body, error);
    if (status != 200) return status ? std::format(L"The download failed with status {}.", status) : error;
    if (Sha256Hex(body) != release.sha256) return L"The download didn't match its checksum, so it wasn't installed.";
    if (body.size() < 2 || body[0] != 'M' || body[1] != 'Z') return L"The download isn't a Windows program.";

    // Windows lets a running program's file be renamed, though not deleted or overwritten.
    const std::wstring program = ProgramPath();
    const std::wstring downloaded = program + L".new";
    const std::wstring previous = program + L".old";

    const HANDLE file = CreateFileW(downloaded.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return std::format(L"Couldn't save the download next to the program (error {}).", GetLastError());
    DWORD written = 0;
    const bool saved = WriteFile(file, body.data(), static_cast<DWORD>(body.size()), &written, nullptr) &&
                       written == body.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (!saved) {
        DeleteFileW(downloaded.c_str());
        return L"Couldn't save the download. Check that the disk has free space.";
    }

    DeleteFileW(previous.c_str());
    if (!MoveFileExW(program.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD code = GetLastError();
        DeleteFileW(downloaded.c_str());
        return std::format(L"Couldn't replace the program file (error {}).", code);
    }
    if (!MoveFileExW(downloaded.c_str(), program.c_str(), 0)) {
        const DWORD code = GetLastError();
        MoveFileExW(previous.c_str(), program.c_str(), 0);  // put the current version back
        DeleteFileW(downloaded.c_str());
        return std::format(L"Couldn't put the new version in place (error {}).", code);
    }
    return {};
}

bool LaunchUpdatedVersion() {
    const std::wstring program = ProgramPath();
    std::wstring command = std::format(L"\"{}\" --after-update {}", program, GetCurrentProcessId());
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
        return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

void CleanUpAfterUpdate() {
    DeleteFileW((ProgramPath() + L".old").c_str());
}

#include "stdafx.h"
#include "native_mod_trust_win.h"

#include <array>
#include <chrono>
#include <memory>
#include <windows.h>
#include <winhttp.h>

namespace NativeMods
{
std::optional<std::string> DownloadTrustManifest()
{
    using InternetHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    constexpr int TimeoutMs = 3000;
    constexpr size_t MaxManifestBytes = 256 * 1024;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

    const InternetHandle session{ WinHttpOpen(L"CSForge", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0), &WinHttpCloseHandle };
    if (!session || !WinHttpSetTimeouts(session.get(), TimeoutMs, TimeoutMs, TimeoutMs, TimeoutMs))
    {
        return std::nullopt;
    }
    const InternetHandle connection{ WinHttpConnect(session.get(), L"raw.githubusercontent.com",
        INTERNET_DEFAULT_HTTPS_PORT, 0), &WinHttpCloseHandle };
    if (!connection)
    {
        return std::nullopt;
    }
    const InternetHandle request{ WinHttpOpenRequest(connection.get(), L"GET",
        L"/Fawnv/trusted_dlls/main/trusted_dlls.json", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH), &WinHttpCloseHandle };
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))
        || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
        || !WinHttpReceiveResponse(request.get(), nullptr))
    {
        return std::nullopt;
    }
    DWORD status{}, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)
        || status != HTTP_STATUS_OK)
    {
        return std::nullopt;
    }

    std::string body;
    std::array<char, 8192> buffer;
    while (std::chrono::steady_clock::now() < deadline)
    {
        DWORD read{};
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)
            || read > MaxManifestBytes - body.size())
        {
            return std::nullopt;
        }
        if (read == 0)
        {
            return body;
        }
        body.append(buffer.data(), read);
    }
    return std::nullopt;
}
}

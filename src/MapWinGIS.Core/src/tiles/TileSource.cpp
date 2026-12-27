// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileSource.cpp
 * @brief Implements WinHTTP tile retrieval and background GDAL image decoding.
 */
#include "mapwingis/tiles/TileSource.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <future>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include <windows.h>
#include <wininet.h>
#include <winhttp.h>
#include <cpl_conv.h>
#include <cpl_string.h>
#include <gdal.h>
#include <gdal_priv.h>

#include "internal/GdalExecution.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wininet.lib")

namespace mwg
{
    namespace
    {
        constexpr std::int64_t kSecondsPerDay = 24 * 60 * 60;
        constexpr std::int64_t kMinimumCacheSeconds = 7 * kSecondsPerDay;
        constexpr std::size_t kMaximumEncodedBytes = 16 * 1024 * 1024;
        constexpr std::size_t kMaximumDecodedPixels = 16 * 1024 * 1024;
        constexpr int kMaximumDecodedDimension = 8192;
        std::atomic_uint64_t g_imageSequence{0};

        class VirtualFileGuard
        {
        public:
            explicit VirtualFileGuard(std::string path) : _path(std::move(path)) {}
            ~VirtualFileGuard() { VSIUnlink(_path.c_str()); }

            VirtualFileGuard(const VirtualFileGuard&) = delete;
            VirtualFileGuard& operator=(const VirtualFileGuard&) = delete;

        private:
            std::string _path;
        };

        using WinHttpHandle =
            std::unique_ptr<std::remove_pointer_t<HINTERNET>,
                            decltype([](HINTERNET handle)
                            {
                                if (handle != nullptr)
                                    WinHttpCloseHandle(handle);
                            })>;

        class ActiveWinHttpRequest
        {
        public:
            ActiveWinHttpRequest() = default;

            [[nodiscard]] bool Set(HINTERNET request)
            {
                {
                    const std::lock_guard lock(_mutex);
                    if (!_cancelled)
                    {
                        _request = request;
                        return true;
                    }
                }
                WinHttpCloseHandle(request);
                return false;
            }

            [[nodiscard]] HINTERNET Handle() const noexcept
            {
                const std::lock_guard lock(_mutex);
                return _request;
            }

            void Cancel() noexcept
            {
                HINTERNET request = nullptr;
                {
                    const std::lock_guard lock(_mutex);
                    _cancelled = true;
                    request = _request;
                    _request = nullptr;
                }
                if (request != nullptr)
                    WinHttpCloseHandle(request);
            }

            void Close() noexcept
            {
                HINTERNET request = nullptr;
                {
                    const std::lock_guard lock(_mutex);
                    request = _request;
                    _request = nullptr;
                }
                if (request != nullptr)
                    WinHttpCloseHandle(request);
            }

            ~ActiveWinHttpRequest()
            {
                Close();
            }

            ActiveWinHttpRequest(const ActiveWinHttpRequest&) = delete;
            ActiveWinHttpRequest& operator=(const ActiveWinHttpRequest&) = delete;

        private:
            mutable std::mutex _mutex;
            HINTERNET _request = nullptr;
            bool _cancelled = false;
        };

        [[nodiscard]] std::wstring ToWide(const std::string_view text)
        {
            if (text.empty())
                return {};
            if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                throw InvalidArgument("Tile URL is too long");
            const int length = MultiByteToWideChar(
                CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            if (length <= 0)
                throw CoreError("Cannot convert tile URL to Unicode");
            std::wstring result(static_cast<std::size_t>(length), L'\0');
            if (MultiByteToWideChar(
                    CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                    result.data(), length) != length)
            {
                throw CoreError("Cannot convert tile URL to Unicode");
            }
            return result;
        }

        [[nodiscard]] std::string ToUtf8(const std::wstring_view text)
        {
            if (text.empty())
                return {};
            if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                throw CoreError("HTTP header is too long");
            const int length = WideCharToMultiByte(
                CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                nullptr, 0, nullptr, nullptr);
            if (length <= 0)
                return {};
            std::string result(static_cast<std::size_t>(length), '\0');
            if (WideCharToMultiByte(
                    CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                    result.data(), length, nullptr, nullptr) != length)
            {
                throw CoreError("Cannot convert HTTP response to UTF-8");
            }
            return result;
        }

        [[nodiscard]] std::string WinHttpFailure(const std::string_view operation)
        {
            return std::string(operation) + " (Windows error " +
                   std::to_string(GetLastError()) + ")";
        }

        void ThrowIfCancelled(const TileCancellationToken& token)
        {
            if (token.IsCancellationRequested())
                throw CoreError("Tile request was cancelled");
        }

        [[nodiscard]] std::string HeaderValue(
            const std::string_view raw, const std::string_view name,
            const bool combine = false)
        {
            std::string result;
            std::size_t lineStart = 0;
            while (lineStart < raw.size())
            {
                std::size_t lineEnd = raw.find("\r\n", lineStart);
                if (lineEnd == std::string_view::npos)
                    lineEnd = raw.size();
                const std::string_view line = raw.substr(lineStart, lineEnd - lineStart);
                const std::size_t colon = line.find(':');
                if (colon != std::string_view::npos &&
                    colon == name.size() &&
                    [&]
                    {
                        for (std::size_t index = 0; index < name.size(); ++index)
                        {
                            if (std::tolower(static_cast<unsigned char>(line[index])) !=
                                std::tolower(static_cast<unsigned char>(name[index])))
                            {
                                return false;
                            }
                        }
                        return true;
                    }())
                {
                    const std::size_t valueStart =
                        line.find_first_not_of(" \t", colon + 1);
                    if (combine && !result.empty())
                        result += ",";
                    if (valueStart != std::string_view::npos)
                    {
                        if (!result.empty() && result.back() != ',')
                            result += ",";
                        result.append(line.substr(valueStart));
                    }
                    if (!combine)
                        return result;
                }
                lineStart = lineEnd + 2;
            }
            return result;
        }

        [[nodiscard]] std::string QueryHeaders(HINTERNET request)
        {
            DWORD length = 0;
            if (WinHttpQueryHeaders(
                    request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                    nullptr, &length, WINHTTP_NO_HEADER_INDEX) ||
                GetLastError() != ERROR_INSUFFICIENT_BUFFER)
            {
                return {};
            }

            std::wstring headers((length + 1) / sizeof(wchar_t), L'\0');
            if (!WinHttpQueryHeaders(
                    request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                    headers.data(), &length, WINHTTP_NO_HEADER_INDEX))
            {
                throw CoreError(WinHttpFailure("Cannot query tile response headers"));
            }
            headers.resize(length / sizeof(wchar_t));
            return ToUtf8(headers);
        }

        [[nodiscard]] int QueryStatusCode(HINTERNET request)
        {
            DWORD status = 0;
            DWORD size = sizeof(status);
            if (!WinHttpQueryHeaders(
                    request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
            {
                throw CoreError(WinHttpFailure("Cannot read tile HTTP status"));
            }
            return static_cast<int>(status);
        }

        [[nodiscard]] std::int64_t UnixNow() noexcept
        {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
        }

        [[nodiscard]] std::optional<std::int64_t> ParseHttpTime(
            const std::string_view text)
        {
            if (text.empty())
                return std::nullopt;
            SYSTEMTIME systemTime{};
            const std::wstring wide = ToWide(text);
            if (!InternetTimeToSystemTimeW(wide.c_str(), &systemTime, 0))
                return std::nullopt;

            FILETIME utc{};
            if (!SystemTimeToFileTime(&systemTime, &utc))
                return std::nullopt;
            ULARGE_INTEGER value{};
            value.LowPart = utc.dwLowDateTime;
            value.HighPart = utc.dwHighDateTime;
            constexpr std::uint64_t kWindowsEpochOffset = 11644473600ULL;
            const std::uint64_t seconds = value.QuadPart / 10'000'000ULL;
            if (seconds < kWindowsEpochOffset)
                return std::nullopt;
            return static_cast<std::int64_t>(seconds - kWindowsEpochOffset);
        }

        [[nodiscard]] std::int64_t ParseAge(const std::string_view age)
        {
            std::int64_t seconds = 0;
            const auto parsed = std::from_chars(
                age.data(), age.data() + age.size(), seconds);
            return parsed.ec == std::errc{} &&
                           parsed.ptr == age.data() + age.size() &&
                           seconds >= 0
                       ? seconds
                       : 0;
        }

        [[nodiscard]] std::optional<std::int64_t> ParseMaxAge(
            const std::string_view cacheControl)
        {
            std::size_t offset = 0;
            while (offset < cacheControl.size())
            {
                const std::size_t comma = cacheControl.find(',', offset);
                const std::size_t end =
                    comma == std::string_view::npos ? cacheControl.size() : comma;
                const std::string_view directive = cacheControl.substr(offset, end - offset);
                const std::size_t equal = directive.find('=');
                if (equal != std::string_view::npos)
                {
                    const auto trimmed = directive.substr(0, equal);
                    const auto nameBegin = trimmed.find_first_not_of(" \t");
                    const auto nameEnd = trimmed.find_last_not_of(" \t");
                    if (nameBegin != std::string_view::npos &&
                        nameEnd != std::string_view::npos &&
                        nameEnd - nameBegin + 1 == 7 &&
                        [&]
                        {
                            constexpr std::string_view expected = "max-age";
                            for (std::size_t index = 0; index < expected.size(); ++index)
                            {
                                if (std::tolower(static_cast<unsigned char>(
                                        trimmed[nameBegin + index])) !=
                                    std::tolower(static_cast<unsigned char>(expected[index])))
                                {
                                    return false;
                                }
                            }
                            return true;
                        }())
                    {
                        auto value = directive.substr(equal + 1);
                        const std::size_t valueBegin =
                            value.find_first_not_of(" \t");
                        if (valueBegin == std::string_view::npos)
                            break;
                        const std::size_t valueEnd =
                            value.find_last_not_of(" \t");
                        value = value.substr(
                            valueBegin, valueEnd - valueBegin + 1);
                        if (!value.empty() && value.front() == '"')
                            value.remove_prefix(1);
                        if (!value.empty() && value.back() == '"')
                            value.remove_suffix(1);
                        std::int64_t seconds = 0;
                        const auto parsed = std::from_chars(
                            value.data(), value.data() + value.size(), seconds);
                        if (parsed.ec == std::errc{} &&
                            parsed.ptr == value.data() + value.size() &&
                            seconds >= 0)
                        {
                            return seconds;
                        }
                    }
                }
                offset = comma == std::string_view::npos ? cacheControl.size() : comma + 1;
            }
            return std::nullopt;
        }

        [[nodiscard]] bool HasCacheDirective(
            const std::string_view cacheControl, const std::string_view wanted)
        {
            std::size_t offset = 0;
            while (offset < cacheControl.size())
            {
                const std::size_t comma = cacheControl.find(',', offset);
                const std::size_t end =
                    comma == std::string_view::npos ? cacheControl.size() : comma;
                const std::size_t equal = cacheControl.find('=', offset);
                const std::size_t directiveEnd =
                    equal != std::string_view::npos && equal < end ? equal : end;
                std::size_t begin = offset;
                while (begin < directiveEnd &&
                       std::isspace(static_cast<unsigned char>(cacheControl[begin])) != 0)
                {
                    ++begin;
                }
                std::size_t finish = directiveEnd;
                while (finish > begin &&
                       std::isspace(static_cast<unsigned char>(cacheControl[finish - 1])) != 0)
                {
                    --finish;
                }
                const std::string_view directive = cacheControl.substr(begin, finish - begin);
                if (directive.size() == wanted.size())
                {
                    bool equalText = true;
                    for (std::size_t index = 0; index < directive.size(); ++index)
                    {
                        if (std::tolower(static_cast<unsigned char>(directive[index])) !=
                            std::tolower(static_cast<unsigned char>(wanted[index])))
                        {
                            equalText = false;
                            break;
                        }
                    }
                    if (equalText)
                        return true;
                }
                offset = comma == std::string_view::npos ? cacheControl.size() : comma + 1;
            }
            return false;
        }

        [[nodiscard]] std::int64_t Expiration(
            const TileHttpResponse& response, const std::int64_t now)
        {
            if (HasCacheDirective(response.cacheControl, "no-cache") ||
                HasCacheDirective(response.cacheControl, "no-store"))
            {
                return now;
            }

            const auto maxAge = ParseMaxAge(response.cacheControl);
            if (maxAge)
            {
                std::int64_t currentAge = ParseAge(response.age);
                if (const auto date = ParseHttpTime(response.date))
                    currentAge = std::max(currentAge, std::max<std::int64_t>(0, now - *date));
                const auto remaining =
                    currentAge >= *maxAge ? 0 : *maxAge - currentAge;
                return now + std::min(
                    remaining, std::numeric_limits<std::int64_t>::max() - now);
            }

            if (const auto expires = ParseHttpTime(response.expires))
                return *expires;

            return now + kMinimumCacheSeconds;
        }

        [[nodiscard]] TileHttpResponse DownloadOverWinHttp(
            const TileHttpRequest& request,
            const std::shared_ptr<ActiveWinHttpRequest>& activeRequest)
        {
            const bool trace = ::GetEnvironmentVariableW(L"MWG_TILE_HTTP_TRACE", nullptr, 0) > 1;
            auto tracef = [&](const char* fmt, auto... args)
            {
                if (!trace) return;
                std::string line = "[tile-trace] ";
                char buffer[512];
                if (std::snprintf(buffer, sizeof(buffer), fmt, args...) > 0)
                    line += buffer;
                line += '\n';
                ::OutputDebugStringA(line.c_str());
                std::fprintf(stderr, "%s", line.c_str());
                std::fflush(stderr);
            };
            const std::wstring userAgent = ToWide(request.userAgent);
            const WinHttpHandle session(
                WinHttpOpen(
                    userAgent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
            tracef("WinHttpOpen -> %p lastError=%lu", static_cast<void*>(session.get()), ::GetLastError());
            if (!session)
                throw CoreError(WinHttpFailure("Cannot create WinHTTP session"));
            if (!WinHttpSetTimeouts(session.get(), 5000, 5000, 10000, 10000))
                throw CoreError(WinHttpFailure("Cannot configure tile HTTP timeouts"));

            const std::wstring url = ToWide(request.url);
            tracef("url=%ls ua=%ls", url.c_str(), userAgent.c_str());
            URL_COMPONENTS components{};
            components.dwStructSize = sizeof(components);
            components.dwHostNameLength = static_cast<DWORD>(-1);
            components.dwUrlPathLength = static_cast<DWORD>(-1);
            components.dwExtraInfoLength = static_cast<DWORD>(-1);
            if (!WinHttpCrackUrl(url.c_str(), 0, 0, &components))
                throw CoreError(WinHttpFailure("Cannot parse tile URL"));

            const std::wstring host(
                components.lpszHostName, components.dwHostNameLength);
            std::wstring path(
                components.lpszUrlPath, components.dwUrlPathLength);
            if (components.lpszExtraInfo != nullptr &&
                components.dwExtraInfoLength > 0)
            {
                path.append(
                    components.lpszExtraInfo, components.dwExtraInfoLength);
            }
            tracef("host=%ls port=%u scheme=%u path=%ls",
                   host.c_str(), components.nPort, components.nScheme, path.c_str());
            const WinHttpHandle connection(WinHttpConnect(
                session.get(), host.c_str(), components.nPort, 0));
            tracef("WinHttpConnect -> %p lastError=%lu", static_cast<void*>(connection.get()), ::GetLastError());
            if (!connection)
                throw CoreError(WinHttpFailure("Cannot connect to tile server"));

            const DWORD flags =
                components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
            const HINTERNET rawHttpRequest = WinHttpOpenRequest(
                connection.get(), L"GET", path.c_str(), nullptr,
                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
            tracef("WinHttpOpenRequest -> %p lastError=%lu", static_cast<void*>(rawHttpRequest), ::GetLastError());
            if (rawHttpRequest == nullptr)
                throw CoreError(WinHttpFailure("Cannot create tile HTTP request"));
            if (!activeRequest->Set(rawHttpRequest))
                throw CoreError("Tile request was cancelled");

            std::wstring extraHeaders =
                L"Accept: image/png,image/*;q=0.8\r\nAccept-Encoding: identity\r\n";
            if (!request.ifNoneMatch.empty())
                extraHeaders += L"If-None-Match: " + ToWide(request.ifNoneMatch) + L"\r\n";
            if (!request.ifModifiedSince.empty())
                extraHeaders +=
                    L"If-Modified-Since: " + ToWide(request.ifModifiedSince) + L"\r\n";
            if (!WinHttpAddRequestHeaders(
                    activeRequest->Handle(), extraHeaders.c_str(),
                    static_cast<DWORD>(extraHeaders.size()), WINHTTP_ADDREQ_FLAG_ADD))
            {
                throw CoreError(WinHttpFailure("Cannot add tile HTTP headers"));
            }
            tracef("headers added: %ls", extraHeaders.c_str());

            if (!WinHttpSendRequest(
                    activeRequest->Handle(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
            {
                throw CoreError(WinHttpFailure("Cannot send tile HTTP request"));
            }
            tracef("sent");
            if (!WinHttpReceiveResponse(activeRequest->Handle(), nullptr))
            {
                const DWORD receiveError = ::GetLastError();
                tracef("receive failed error=%lu", receiveError);
                ::SetLastError(receiveError);
                throw CoreError(WinHttpFailure("Cannot receive tile HTTP response"));
            }
            tracef("received");

            TileHttpResponse response;
            response.statusCode = QueryStatusCode(activeRequest->Handle());
            const std::string headers = QueryHeaders(activeRequest->Handle());
            response.cacheControl = HeaderValue(headers, "Cache-Control", true);
            response.expires = HeaderValue(headers, "Expires");
            response.date = HeaderValue(headers, "Date");
            response.age = HeaderValue(headers, "Age");
            response.etag = HeaderValue(headers, "ETag");
            response.lastModified = HeaderValue(headers, "Last-Modified");

            std::array<std::uint8_t, 64 * 1024> buffer{};
            for (;;)
            {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(
                        activeRequest->Handle(), &available))
                    throw CoreError(WinHttpFailure("Cannot inspect tile HTTP response"));
                if (available == 0)
                    break;
                const DWORD readSize = std::min(
                    available, static_cast<DWORD>(buffer.size()));
                DWORD read = 0;
                if (!WinHttpReadData(
                        activeRequest->Handle(),
                        buffer.data(), readSize, &read))
                {
                    throw CoreError(WinHttpFailure("Cannot read tile HTTP response"));
                }
                if (read > kMaximumEncodedBytes - response.bytes.size())
                    throw CoreError("Tile HTTP response is too large");
                response.bytes.insert(
                    response.bytes.end(), buffer.begin(), buffer.begin() + read);
            }
            return response;
        }
    }

    void TileCancellationToken::Cancel() noexcept
    {
        _cancelled.store(true, std::memory_order_relaxed);
    }

    bool TileCancellationToken::IsCancellationRequested() const noexcept
    {
        return _cancelled.load(std::memory_order_relaxed);
    }

    TileHttpClient::~TileHttpClient() = default;

    TileHttpResponse WinHttpTileClient::Get(
        const TileHttpRequest& request,
        const TileCancellationToken& cancellationToken)
    {
        ThrowIfCancelled(cancellationToken);
        if (request.url.empty() || request.userAgent.empty())
            throw InvalidArgument("Tile HTTP request requires a URL and User-Agent");

        const auto activeRequest = std::make_shared<ActiveWinHttpRequest>();
        std::packaged_task<TileHttpResponse()> operation(
            [request, activeRequest]
            { return DownloadOverWinHttp(request, activeRequest); });
        if (::GetEnvironmentVariableW(L"MWG_TILE_HTTP_TRACE", nullptr, 0) > 1)
        {
            // Trace-mode bisect: run synchronously on the calling thread.
            operation();
            return operation.get_future().get();
        }
        std::future<TileHttpResponse> result = operation.get_future();
        std::thread worker(std::move(operation));
        for (;;)
        {
            if (result.wait_for(std::chrono::milliseconds(25)) ==
                std::future_status::ready)
            {
                worker.join();
                return result.get();
            }
            if (cancellationToken.IsCancellationRequested())
            {
                activeRequest->Cancel();
                worker.join();
                throw CoreError("Tile request was cancelled");
            }
        }
    }

    class TileSource::Impl
    {
    public:
        Impl(
            TileProvider providerValue,
            std::shared_ptr<TileHttpClient> clientValue,
            TileDiagnosticCallback diagnosticCallbackValue)
            : provider(std::move(providerValue)),
              httpClient(std::move(clientValue)),
              diagnosticCallback(std::move(diagnosticCallbackValue))
        {
        }

        void ReportDiagnostic(std::string_view message) const noexcept
        {
            if (!diagnosticCallback)
                return;
            try
            {
                diagnosticCallback(message);
            }
            catch (...)
            {
            }
        }

        TileProvider provider;
        std::shared_ptr<TileHttpClient> httpClient;
        TileDiagnosticCallback diagnosticCallback;
    };

    TileSource::TileSource(
        TileProvider provider,
        std::shared_ptr<TileHttpClient> httpClient,
        TileDiagnosticCallback diagnosticCallback)
        : _impl(std::make_unique<Impl>(
              std::move(provider),
              std::move(httpClient),
              std::move(diagnosticCallback)))
    {
        if (!_impl->httpClient)
            throw InvalidArgument("TileSource requires an HTTP client");
        GdalEnvironment::Initialize();
    }

    TileSource::~TileSource() = default;

    TileDownload TileSource::Download(
        const TileCoordinate& coordinate,
        const TileCacheMetadata* cachedMetadata,
        const TileCancellationToken& cancellationToken)
    {
        TileHttpRequest request;
        request.url = _impl->provider.BuildUrl(coordinate);
        request.userAgent = _impl->provider.UserAgent();
        if (cachedMetadata != nullptr)
        {
            request.ifNoneMatch = cachedMetadata->etag;
            request.ifModifiedSince = cachedMetadata->lastModified;
        }

        _impl->ReportDiagnostic(
            "Tile HTTP GET " + request.url +
            (cachedMetadata == nullptr
                 ? std::string{}
                 : std::string{" (conditional cache validation)"}));
        TileHttpResponse response;
        try
        {
            response =
                _impl->httpClient->Get(request, cancellationToken);
        }
        catch (const std::exception& error)
        {
            _impl->ReportDiagnostic(
                "Tile HTTP GET " + request.url + " failed: " + error.what());
            throw;
        }
        _impl->ReportDiagnostic(
            "Tile HTTP GET " + request.url + " returned HTTP " +
            std::to_string(response.statusCode) + " with " +
            std::to_string(response.bytes.size()) + " bytes");
        ThrowIfCancelled(cancellationToken);
        if (response.statusCode == 304)
        {
            if (cachedMetadata == nullptr)
                throw CoreError("Tile server returned 304 without a cached tile");
            TileDownload download;
            download.notModified = true;
            download.shouldCache =
                !HasCacheDirective(response.cacheControl, "no-store");
            download.metadata = *cachedMetadata;
            const std::int64_t now = UnixNow();
            const bool hasExplicitFreshness =
                ParseMaxAge(response.cacheControl).has_value() ||
                HasCacheDirective(response.cacheControl, "no-cache") ||
                HasCacheDirective(response.cacheControl, "no-store") ||
                !response.expires.empty();
            if (hasExplicitFreshness)
            {
                download.metadata.expiresAt = Expiration(response, now);
            }
            else
            {
                const auto previousLifetime = std::max<std::int64_t>(
                    0, cachedMetadata->expiresAt - cachedMetadata->storedAt);
                download.metadata.expiresAt =
                    now + std::min(
                        previousLifetime,
                        std::numeric_limits<std::int64_t>::max() - now);
            }
            download.metadata.storedAt = now;
            if (!response.etag.empty())
                download.metadata.etag = response.etag;
            if (!response.lastModified.empty())
                download.metadata.lastModified = response.lastModified;
            return download;
        }
        if (response.statusCode < 200 || response.statusCode >= 300)
        {
            throw CoreError(
                "Tile request failed with HTTP status " +
                std::to_string(response.statusCode));
        }
        if (response.bytes.empty())
            throw CoreError("Tile server returned an empty image");

        const std::int64_t now = UnixNow();
        TileDownload download;
        download.shouldCache =
            !HasCacheDirective(response.cacheControl, "no-store");
        download.image = Decode(response.bytes);
        download.encodedBytes = response.bytes;
        download.metadata.storedAt = now;
        download.metadata.expiresAt = Expiration(response, now);
        download.metadata.etag = response.etag;
        download.metadata.lastModified = response.lastModified;
        return download;
    }

    std::shared_ptr<const TileImage> TileSource::Decode(
        const std::span<const std::uint8_t> encodedBytes) const
    {
        if (encodedBytes.empty())
            throw InvalidArgument("Cannot decode an empty tile image");
        if (encodedBytes.size() > kMaximumEncodedBytes)
            throw InvalidArgument("Encoded tile image is too large");

        const detail::GdalExecutionLock executionLock;
        const GdalEnvironment::QuietScope quiet;
        const std::string path =
            "/vsimem/mwg-tile-" + std::to_string(g_imageSequence.fetch_add(1)) + ".img";
        const VirtualFileGuard virtualFile(path);
        VSILFILE* file = VSIFileFromMemBuffer(
            path.c_str(), const_cast<std::uint8_t*>(encodedBytes.data()),
            encodedBytes.size(), FALSE);
        if (file == nullptr)
            throw CoreError("Cannot create in-memory tile image");

        const auto closeFile = std::unique_ptr<
            VSILFILE, decltype([](VSILFILE* value) { if (value) VSIFCloseL(value); })>(file);
        (void)closeFile;

        using Dataset =
            std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
        auto* rawDataset = static_cast<GDALDataset*>(
            GDALOpenEx(
                path.c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY,
                []() -> const char* const*
                {
                    static constexpr const char* kImageDrivers[] = {
                        "PNG", "JPEG", "WEBP", nullptr};
                    return kImageDrivers;
                }(),
                nullptr, nullptr));
        Dataset dataset(rawDataset, GDALClose);
        if (!dataset)
        {
            throw CoreError("Cannot decode tile image");
        }

        const int width = dataset->GetRasterXSize();
        const int height = dataset->GetRasterYSize();
        const int bandCount = dataset->GetRasterCount();
        const auto pixelCountValue =
            static_cast<std::uint64_t>(width) *
            static_cast<std::uint64_t>(height);
        if (width <= 0 || height <= 0 || bandCount < 1 ||
            width > kMaximumDecodedDimension ||
            height > kMaximumDecodedDimension ||
            pixelCountValue > kMaximumDecodedPixels ||
            pixelCountValue > std::numeric_limits<std::size_t>::max() / 4)
        {
            throw CoreError("Tile image dimensions are invalid");
        }

        const auto pixelCount =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        auto image = std::make_shared<TileImage>();
        image->width = static_cast<std::uint32_t>(width);
        image->height = static_cast<std::uint32_t>(height);
        image->rgba.resize(pixelCount * 4);

        std::vector<std::uint8_t> band(pixelCount);
        const auto readBand = [&](const int bandIndex)
        {
            GDALRasterBand* rasterBand = dataset->GetRasterBand(bandIndex);
            if (rasterBand == nullptr ||
                rasterBand->RasterIO(
                    GF_Read, 0, 0, width, height, band.data(),
                    width, height, GDT_Byte, 0, 0) != CE_None)
            {
                throw CoreError("Cannot read tile image pixels");
            }
        };

        GDALRasterBand* firstBand = dataset->GetRasterBand(1);
        const bool palette =
            bandCount == 1 &&
            firstBand != nullptr &&
            firstBand->GetColorInterpretation() == GCI_PaletteIndex;
        if (palette)
        {
            const GDALColorTable* colorTable = firstBand->GetColorTable();
            if (colorTable == nullptr)
                throw CoreError("Tile palette is unavailable");
            readBand(1);
            for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
            {
                GDALColorEntry color{};
                if (!colorTable->GetColorEntryAsRGB(band[pixel], &color))
                    throw CoreError("Tile palette entry is unavailable");
                image->rgba[pixel * 4] = static_cast<std::uint8_t>(color.c1);
                image->rgba[pixel * 4 + 1] = static_cast<std::uint8_t>(color.c2);
                image->rgba[pixel * 4 + 2] = static_cast<std::uint8_t>(color.c3);
                image->rgba[pixel * 4 + 3] = static_cast<std::uint8_t>(color.c4);
            }
        }
        else if (bandCount == 1 || bandCount == 2)
        {
            readBand(1);
            for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
            {
                image->rgba[pixel * 4] = band[pixel];
                image->rgba[pixel * 4 + 1] = image->rgba[pixel * 4];
                image->rgba[pixel * 4 + 2] = image->rgba[pixel * 4];
                image->rgba[pixel * 4 + 3] = 255;
            }
            if (bandCount == 2)
            {
                readBand(2);
                for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
                    image->rgba[pixel * 4 + 3] = band[pixel];
            }
        }
        else
        {
            for (int sourceBand = 1; sourceBand <= 3; ++sourceBand)
            {
                readBand(sourceBand);
                for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
                    image->rgba[pixel * 4 + sourceBand - 1] = band[pixel];
            }
            for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
                image->rgba[pixel * 4 + 3] = 255;
            if (bandCount >= 4)
            {
                readBand(4);
                for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
                    image->rgba[pixel * 4 + 3] = band[pixel];
            }
        }

        const int maskFlags = firstBand->GetMaskFlags();
        if ((maskFlags & GMF_ALL_VALID) == 0 &&
            (maskFlags & GMF_ALPHA) == 0)
        {
            GDALRasterBand* maskBand = firstBand->GetMaskBand();
            if (maskBand == nullptr ||
                maskBand->RasterIO(
                    GF_Read, 0, 0, width, height, band.data(),
                    width, height, GDT_Byte, 0, 0) != CE_None)
            {
                throw CoreError("Cannot read tile image validity mask");
            }
            for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
            {
                image->rgba[pixel * 4 + 3] =
                    static_cast<std::uint8_t>(
                        static_cast<unsigned int>(
                            image->rgba[pixel * 4 + 3]) *
                        band[pixel] / 255u);
            }
        }

        dataset.reset();
        return image;
    }
}

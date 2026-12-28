// SPDX-License-Identifier: MPL-2.0

/**
 * @file TileManagerTests.cpp
 * @brief Tests tile downloading, cache reuse, request deduplication,
 *        cancellation, HTTP failure handling, and PNG decoding. An opt-in live
 *        test downloads and caches a real OpenStreetMap tile.
 */
#include <gtest/gtest.h>

#include <WinSock2.h>
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

#include <cpl_vsi.h>
#include <gdal.h>
#include <gdal_priv.h>

#include "TestData.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/tiles/TileManager.h"

using namespace mwg;

namespace
{
    class ScopedWinsock
    {
    public:
        ScopedWinsock()
            : _started(WSAStartup(MAKEWORD(2, 2), &_data) == 0)
        {
        }

        ~ScopedWinsock()
        {
            if (_started)
                WSACleanup();
        }

        [[nodiscard]] bool IsValid() const noexcept { return _started; }

    private:
        WSADATA _data{};
        bool _started = false;
    };

    class ScopedEnvironmentVariable
    {
    public:
        ScopedEnvironmentVariable(
            const wchar_t* name, const wchar_t* value)
            : _name(name)
        {
            std::vector<wchar_t> previous(32'768);
            const DWORD length = GetEnvironmentVariableW(
                name, previous.data(), static_cast<DWORD>(previous.size()));
            _existed =
                length > 0 &&
                length < static_cast<DWORD>(previous.size());
            if (_existed)
                _previous.assign(previous.data(), length);
            _setSuccessfully = SetEnvironmentVariableW(name, value) != 0;
        }

        ~ScopedEnvironmentVariable()
        {
            SetEnvironmentVariableW(
                _name.c_str(),
                _existed ? _previous.c_str() : nullptr);
        }

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _setSuccessfully;
        }

    private:
        std::wstring _name;
        std::wstring _previous;
        bool _existed = false;
        bool _setSuccessfully = false;
    };

    class LoopbackListener
    {
    public:
        LoopbackListener()
            : _socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP))
        {
            if (_socket == INVALID_SOCKET)
                return;
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            if (bind(
                    _socket,
                    reinterpret_cast<const sockaddr*>(&address),
                    sizeof(address)) == SOCKET_ERROR ||
                listen(_socket, 4) == SOCKET_ERROR)
            {
                Close();
                return;
            }
            int length = sizeof(address);
            if (getsockname(
                    _socket,
                    reinterpret_cast<sockaddr*>(&address),
                    &length) == SOCKET_ERROR)
            {
                Close();
                return;
            }
            _port = ntohs(address.sin_port);
        }

        ~LoopbackListener() { Close(); }

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _socket != INVALID_SOCKET;
        }

        [[nodiscard]] SOCKET Handle() const noexcept { return _socket; }
        [[nodiscard]] unsigned short Port() const noexcept { return _port; }

        void Close() noexcept
        {
            if (_socket != INVALID_SOCKET)
            {
                closesocket(_socket);
                _socket = INVALID_SOCKET;
            }
        }

    private:
        SOCKET _socket = INVALID_SOCKET;
        unsigned short _port = 0;
    };

    class ScopedLogHandlerReset
    {
    public:
        ScopedLogHandlerReset() = default;
        ~ScopedLogHandlerReset()
        {
            GdalEnvironment::SetLogHandler({});
        }

        ScopedLogHandlerReset(
            const ScopedLogHandlerReset&) = delete;
        ScopedLogHandlerReset& operator=(
            const ScopedLogHandlerReset&) = delete;
    };

    class ResultWaiter
    {
    public:
        void Receive(const TileRequestResult& result)
        {
            const std::lock_guard lock(mutex);
            results.push_back(result);
            condition.notify_all();
        }

        [[nodiscard]] bool Wait(
            const std::size_t count,
            const std::chrono::seconds timeout = std::chrono::seconds(5))
        {
            std::unique_lock lock(mutex);
            return condition.wait_for(
                lock, timeout,
                [this, count] { return results.size() >= count; });
        }

        [[nodiscard]] TileRequestResult At(const std::size_t index)
        {
            const std::lock_guard lock(mutex);
            return results.at(index);
        }

        [[nodiscard]] std::size_t Count()
        {
            const std::lock_guard lock(mutex);
            return results.size();
        }

    private:
        std::mutex mutex;
        std::condition_variable condition;
        std::vector<TileRequestResult> results;
    };

    class MockHttpClient final : public TileHttpClient
    {
    public:
        [[nodiscard]] TileHttpResponse Get(
            const TileHttpRequest& request,
            const TileCancellationToken& cancellationToken) override
        {
            ++calls;
            {
                const std::lock_guard lock(requestMutex);
                lastRequest = request;
                requestedUrls.push_back(request.url);
            }
            if (request.url.find(targetFragment) != std::string::npos)
            {
                while (!releaseTarget &&
                       !cancellationToken.IsCancellationRequested())
                {
                    std::this_thread::yield();
                }
                if (cancellationToken.IsCancellationRequested())
                    throw CoreError("Mock request cancelled");
            }
            if (block)
            {
                while (!release && !cancellationToken.IsCancellationRequested())
                    std::this_thread::yield();
                if (cancellationToken.IsCancellationRequested())
                    throw CoreError("Mock request cancelled");
            }
            if (fail)
                throw CoreError("Mock download failure");

            TileHttpResponse response = next;
            if (!notModified)
                response.bytes = bytes;
            return response;
        }

        std::atomic<int> calls{0};
        std::atomic_bool block{false};
        std::atomic_bool release{false};
        std::atomic_bool fail{false};
        std::atomic_bool notModified{false};
        std::atomic_bool releaseTarget{false};
        std::string targetFragment{"<never>"};
        mutable std::mutex requestMutex;
        TileHttpRequest lastRequest;
        std::vector<std::string> requestedUrls;
        TileHttpResponse next{
            .statusCode = 200,
            .cacheControl = "max-age=86400",
            .etag = "\"server-etag\"",
            .lastModified = "Wed, 01 Jan 2025 00:00:00 GMT"};
        std::vector<std::uint8_t> bytes;
    };

    [[nodiscard]] std::vector<std::uint8_t> EncodePng(GDALDataset& dataset)
    {
        static std::atomic_int sequence{0};
        const std::string path =
            "/vsimem/mwg-test-tile-" + std::to_string(sequence++) + ".png";
        GDALDriver* png = GetGDALDriverManager()->GetDriverByName("PNG");
        auto copy = std::unique_ptr<GDALDataset>(
            png->CreateCopy(path.c_str(), &dataset, FALSE, nullptr, nullptr, nullptr));
        EXPECT_NE(copy, nullptr);
        if (!copy)
            return {};
        copy->FlushCache();
        copy.reset();

        VSILFILE* file = VSIFOpenL(path.c_str(), "rb");
        EXPECT_NE(file, nullptr);
        VSIStatBufL stat{};
        EXPECT_EQ(VSIStatL(path.c_str(), &stat), 0);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(stat.st_size));
        EXPECT_EQ(
            VSIFReadL(bytes.data(), 1, bytes.size(), file),
            bytes.size());
        VSIFCloseL(file);
        VSIUnlink(path.c_str());
        return bytes;
    }

    [[nodiscard]] std::vector<std::uint8_t> PngBytes()
    {
        GdalEnvironment::Initialize();
        const auto dataset = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("MEM")->Create(
                "", 2, 1, 4, GDT_Byte, nullptr));
        EXPECT_NE(dataset, nullptr);
        if (!dataset)
            return {};
        const std::uint8_t pixels[] = {255, 0, 10, 20, 30, 40, 50, 60};
        for (int band = 1; band <= 4; ++band)
        {
            EXPECT_EQ(
                static_cast<int>(dataset->GetRasterBand(band)->RasterIO(
                    GF_Write, 0, 0, 2, 1,
                    const_cast<std::uint8_t*>(pixels + (band - 1) * 2),
                    2, 1, GDT_Byte, 0, 0)),
                CE_None);
        }
        return EncodePng(*dataset);
    }

    [[nodiscard]] std::vector<std::uint8_t> PalettePngBytes()
    {
        GdalEnvironment::Initialize();
        const auto dataset = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("MEM")->Create(
                "", 2, 1, 1, GDT_Byte, nullptr));
        EXPECT_NE(dataset, nullptr);
        if (!dataset)
            return {};
        const std::uint8_t pixels[]{0, 1};
        EXPECT_EQ(
            static_cast<int>(dataset->GetRasterBand(1)->RasterIO(
                GF_Write, 0, 0, 2, 1, const_cast<std::uint8_t*>(pixels),
                2, 1, GDT_Byte, 0, 0)),
            CE_None);
        GDALColorTable palette(GPI_RGB);
        GDALColorEntry first{10, 20, 30, 40};
        GDALColorEntry second{50, 60, 70, 80};
        palette.SetColorEntry(0, &first);
        palette.SetColorEntry(1, &second);
        EXPECT_EQ(
            static_cast<int>(
                dataset->GetRasterBand(1)->SetColorTable(&palette)),
            CE_None);
        dataset->GetRasterBand(1)->SetColorInterpretation(GCI_PaletteIndex);
        return EncodePng(*dataset);
    }

    [[nodiscard]] std::vector<std::uint8_t> GrayscaleAlphaPngBytes()
    {
        GdalEnvironment::Initialize();
        const auto dataset = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("MEM")->Create(
                "", 2, 1, 2, GDT_Byte, nullptr));
        EXPECT_NE(dataset, nullptr);
        if (!dataset)
            return {};
        const std::uint8_t gray[]{11, 22};
        const std::uint8_t alpha[]{33, 44};
        EXPECT_EQ(
            static_cast<int>(dataset->GetRasterBand(1)->RasterIO(
                GF_Write, 0, 0, 2, 1, const_cast<std::uint8_t*>(gray),
                2, 1, GDT_Byte, 0, 0)),
            CE_None);
        EXPECT_EQ(
            static_cast<int>(dataset->GetRasterBand(2)->RasterIO(
                GF_Write, 0, 0, 2, 1, const_cast<std::uint8_t*>(alpha),
                2, 1, GDT_Byte, 0, 0)),
            CE_None);
        dataset->GetRasterBand(1)->SetColorInterpretation(GCI_GrayIndex);
        dataset->GetRasterBand(2)->SetColorInterpretation(GCI_AlphaBand);
        return EncodePng(*dataset);
    }

    [[nodiscard]] std::vector<std::uint8_t> TransparentGrayscalePngBytes()
    {
        GdalEnvironment::Initialize();
        const auto dataset = std::unique_ptr<GDALDataset>(
            GetGDALDriverManager()->GetDriverByName("MEM")->Create(
                "", 2, 1, 1, GDT_Byte, nullptr));
        EXPECT_NE(dataset, nullptr);
        if (!dataset)
            return {};
        const std::uint8_t gray[]{11, 22};
        EXPECT_EQ(
            static_cast<int>(dataset->GetRasterBand(1)->RasterIO(
                GF_Write, 0, 0, 2, 1, const_cast<std::uint8_t*>(gray),
                2, 1, GDT_Byte, 0, 0)),
            CE_None);
        dataset->GetRasterBand(1)->SetColorInterpretation(GCI_GrayIndex);
        EXPECT_EQ(
            static_cast<int>(
                dataset->GetRasterBand(1)->SetNoDataValue(11)),
            CE_None);
        return EncodePng(*dataset);
    }

    [[nodiscard]] TileManagerOptions Options(
        const std::filesystem::path& diskCachePath = {})
    {
        TileManagerOptions options;
        options.workerCount = 2;
        options.memoryCacheBytes = 1024;
        options.diskCacheBytes = 4096;
        options.diskCachePath = diskCachePath;
        options.failedRequestRetrySeconds = 10;
        return options;
    }
}

TEST(TileSource, DecodesPngAndAppliesMinimumCacheLifetime)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->next.cacheControl.clear();
    client->next.expires.clear();
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);
    TileCancellationToken cancellation;

    const TileDownload download = source.Download({0, 0, 0}, nullptr, cancellation);

    ASSERT_NE(download.image, nullptr);
    EXPECT_EQ(download.image->width, 2u);
    EXPECT_EQ(download.image->height, 1u);
    EXPECT_EQ(download.image->rgba.size(), 8u);
    EXPECT_EQ(download.metadata.expiresAt - download.metadata.storedAt, 7 * 24 * 60 * 60);
}

TEST(TileSource, ReportsRedactedRequestLocationAndHttpResponse)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->next.statusCode = 200;
    std::vector<std::string> diagnostics;
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        client,
        [&diagnostics](const std::string_view message)
        {
            diagnostics.emplace_back(message);
        });

    const TileCancellationToken cancellation;
    (void)source.Download({3, 4, 2}, nullptr, cancellation);

    ASSERT_EQ(diagnostics.size(), 2U);
    EXPECT_NE(
        diagnostics[0].find("https://tile.openstreetmap.org/<redacted>"),
        std::string::npos);
    EXPECT_NE(diagnostics[0].find("z=3 x=4 y=2"), std::string::npos);
    EXPECT_EQ(diagnostics[0].find("/3/4/2.png"), std::string::npos);
    EXPECT_NE(diagnostics[1].find("HTTP 200"), std::string::npos);
    EXPECT_NE(diagnostics[1].find("elapsed-ms="), std::string::npos);
    EXPECT_EQ(client->lastRequest.userAgent, "MapWinGIS6.Tests/1.0");
}

TEST(TileSource, NeverReportsCredentialsOrSecretsInUrlPathsOrQueries)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    const TileProvider provider(
        "private", "Private",
        "https://tiles.example.test/private-token/{z}/{x}/{y}.png?api_key=secret-value",
        "MapWinGIS6.Tests/1.0", "", "", 3857,
        TileAddressingScheme::Xyz,
        {{0, 256, 256, 1, 1,
          {-20'037'508.342789244, -20'037'508.342789244,
            20'037'508.342789244,  20'037'508.342789244}}});
    std::vector<std::string> diagnostics;
    TileSource source(
        provider, client,
        [&diagnostics](const std::string_view message)
        {
            diagnostics.emplace_back(message);
        });

    const TileCancellationToken cancellation;
    (void)source.Download({0, 0, 0}, nullptr, cancellation);

    ASSERT_EQ(diagnostics.size(), 2U);
    for (const std::string& message : diagnostics)
    {
        EXPECT_EQ(message.find("private-token"), std::string::npos);
        EXPECT_EQ(message.find("secret-value"), std::string::npos);
        EXPECT_EQ(message.find("api_key"), std::string::npos);
        EXPECT_NE(message.find("<redacted>"), std::string::npos);
    }
}

TEST(WinHttpTileClient, TraceSettingDoesNotDisableInFlightCancellation)
{
    ScopedWinsock winsock;
    ASSERT_TRUE(winsock.IsValid());

    for (const wchar_t* traceValue : {L"1", L"0"})
    {
        SCOPED_TRACE(traceValue[0] == L'1' ? "trace=1" : "trace=0");
        ScopedEnvironmentVariable trace(
            L"MWG_TILE_HTTP_TRACE", traceValue);
        ASSERT_TRUE(trace.IsValid());
        LoopbackListener listener;
        ASSERT_TRUE(listener.IsValid());

        std::promise<bool> acceptedPromise;
        std::future<bool> accepted = acceptedPromise.get_future();
        std::promise<bool> requestPromise;
        std::future<bool> requestReceived = requestPromise.get_future();
        std::atomic_bool releaseServer{false};
        const SOCKET listenerSocket = listener.Handle();
        std::thread server([&]
        {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(listenerSocket, &readable);
            timeval timeout{5, 0};
            if (select(0, &readable, nullptr, nullptr, &timeout) <= 0)
            {
                acceptedPromise.set_value(false);
                requestPromise.set_value(false);
                return;
            }
            sockaddr_in peerAddress{};
            int addressLength = sizeof(peerAddress);
            const SOCKET peer = accept(
                listenerSocket,
                reinterpret_cast<sockaddr*>(&peerAddress),
                &addressLength);
            if (peer == INVALID_SOCKET)
            {
                acceptedPromise.set_value(false);
                requestPromise.set_value(false);
                return;
            }
            acceptedPromise.set_value(true);
            DWORD receiveTimeout = 1000;
            setsockopt(
                peer, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&receiveTimeout),
                sizeof(receiveTimeout));
            char request[4096]{};
            const int received = recv(
                peer, request, static_cast<int>(sizeof(request)), 0);
            requestPromise.set_value(received > 0);
            while (!releaseServer.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            shutdown(peer, SD_BOTH);
            closesocket(peer);
        });

        TileCancellationToken cancellation;
        auto result = std::async(
            std::launch::async,
            [&cancellation, port = listener.Port()]
            {
                WinHttpTileClient client;
                try
                {
                    (void)client.Get(
                        {"http://127.0.0.1:" + std::to_string(port) + "/slow",
                         "MapWinGIS6.Tests/1.0", {}, {}},
                        cancellation);
                    return false;
                }
                catch (const CoreError& error)
                {
                    return std::string_view(error.what()).find("cancelled") !=
                           std::string_view::npos;
                }
            });

        const bool connectionAccepted =
            accepted.wait_for(std::chrono::seconds(5)) ==
                std::future_status::ready &&
            accepted.get();
        const bool requestWasSent =
            requestReceived.wait_for(std::chrono::seconds(5)) ==
                std::future_status::ready &&
            requestReceived.get();
        cancellation.Cancel();
        const bool returnedPromptly =
            result.wait_for(std::chrono::seconds(2)) ==
            std::future_status::ready;
        releaseServer.store(true, std::memory_order_relaxed);
        listener.Close();
        server.join();

        EXPECT_TRUE(connectionAccepted);
        EXPECT_TRUE(requestWasSent);
        EXPECT_TRUE(returnedPromptly);
        if (returnedPromptly)
            EXPECT_TRUE(result.get());
    }
}

TEST(WinHttpTileClient, RetriesMalformedServerResponseOnANewRequest)
{
    ScopedWinsock winsock;
    ASSERT_TRUE(winsock.IsValid());
    LoopbackListener listener;
    ASSERT_TRUE(listener.IsValid());
    std::atomic_int acceptedRequests{0};
    const SOCKET listenerSocket = listener.Handle();
    std::thread server([&]
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(listenerSocket, &readable);
            timeval timeout{5, 0};
            if (select(0, &readable, nullptr, nullptr, &timeout) <= 0)
                return;
            sockaddr_in peerAddress{};
            int addressLength = sizeof(peerAddress);
            const SOCKET peer = accept(
                listenerSocket,
                reinterpret_cast<sockaddr*>(&peerAddress),
                &addressLength);
            if (peer == INVALID_SOCKET)
                return;
            ++acceptedRequests;
            DWORD receiveTimeout = 1000;
            setsockopt(
                peer, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&receiveTimeout),
                sizeof(receiveTimeout));
            char request[4096]{};
            (void)recv(peer, request, static_cast<int>(sizeof(request)), 0);
            if (attempt == 0)
            {
                constexpr char malformed[] = "not an HTTP response\r\n\r\n";
                (void)send(peer, malformed, sizeof(malformed) - 1, 0);
            }
            else
            {
                constexpr char response[] =
                    "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n"
                    "Connection: close\r\n\r\ntile";
                (void)send(peer, response, sizeof(response) - 1, 0);
            }
            shutdown(peer, SD_BOTH);
            closesocket(peer);
        }
    });

    TileCancellationToken cancellation;
    TileHttpResponse response;
    bool succeeded = false;
    try
    {
        WinHttpTileClient client;
        response = client.Get(
            {"http://127.0.0.1:" + std::to_string(listener.Port()) + "/retry",
             "MapWinGIS6.Tests/1.0", {}, {}},
            cancellation);
        succeeded = true;
    }
    catch (const CoreError&)
    {
    }
    listener.Close();
    server.join();

    EXPECT_TRUE(succeeded);
    EXPECT_EQ(response.statusCode, 200);
    EXPECT_EQ(std::string(response.bytes.begin(), response.bytes.end()), "tile");
    EXPECT_GE(acceptedRequests.load(), 2);
}

TEST(WinHttpTileClient, UsesTlsForHttpsUrls)
{
    ScopedWinsock winsock;
    ASSERT_TRUE(winsock.IsValid());
    LoopbackListener listener;
    ASSERT_TRUE(listener.IsValid());
    const SOCKET listenerSocket = listener.Handle();
    std::atomic_int firstByte{-1};
    TileCancellationToken cancellation;
    std::atomic_bool clientReturned{false};
    std::thread server([&]
    {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listenerSocket, &readable);
        timeval timeout{5, 0};
        if (select(0, &readable, nullptr, nullptr, &timeout) <= 0)
        {
            cancellation.Cancel();
            return;
        }
        const SOCKET peer = accept(listenerSocket, nullptr, nullptr);
        if (peer == INVALID_SOCKET)
        {
            cancellation.Cancel();
            return;
        }
        unsigned char received = 0;
        if (recv(peer, reinterpret_cast<char*>(&received), 1, 0) == 1)
            firstByte = received;
        // Cancel while the connection is still open so the client does not
        // spend time retrying against a closed port.
        cancellation.Cancel();
        while (!clientReturned)
            std::this_thread::yield();
        shutdown(peer, SD_BOTH);
        closesocket(peer);
    });

    try
    {
        WinHttpTileClient client;
        (void)client.Get(
            {"https://127.0.0.1:" + std::to_string(listener.Port()) + "/0/0/0.png",
             "MapWinGIS6.Tests/1.0", {}, {}},
            cancellation);
    }
    catch (const CoreError&)
    {
    }
    clientReturned = true;
    listener.Close();
    server.join();

    // 0x16 starts a TLS handshake record; 'G' would mean a plain-text GET.
    EXPECT_EQ(firstByte.load(), 0x16);
}

TEST(TileSource, SendsValidatorsAndHandlesNotModified)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);
    TileCancellationToken cancellation;
    const TileCacheMetadata cached{
        1, 2, "\"cached-etag\"", "Wed, 01 Jan 2025 00:00:00 GMT"};
    client->next.statusCode = 304;
    client->next.cacheControl = "max-age=120";
    client->notModified = true;

    const TileDownload download = source.Download({0, 0, 0}, &cached, cancellation);

    EXPECT_TRUE(download.notModified);
    EXPECT_EQ(client->lastRequest.ifNoneMatch, "\"cached-etag\"");
    EXPECT_EQ(client->lastRequest.ifModifiedSince, cached.lastModified);
    EXPECT_GT(download.metadata.expiresAt, download.metadata.storedAt);
}

TEST(TileSource, AccountsForResponseAgeWhenCalculatingFreshness)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->next.cacheControl = "max-age=3600";
    client->next.age = "3500";
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);
    TileCancellationToken cancellation;

    const TileDownload download =
        source.Download({0, 0, 0}, nullptr, cancellation);

    EXPECT_GE(download.metadata.expiresAt - download.metadata.storedAt, 99);
    EXPECT_LE(download.metadata.expiresAt - download.metadata.storedAt, 100);
}

TEST(TileSource, RetainsPreviousLifetimeAndUpdatesValidatorsOnBareNotModified)
{
    auto client = std::make_shared<MockHttpClient>();
    client->next.statusCode = 304;
    client->next.cacheControl.clear();
    client->next.etag = "\"fresh-etag\"";
    client->next.lastModified = "Thu, 02 Jan 2025 00:00:00 GMT";
    client->notModified = true;
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);
    TileCancellationToken cancellation;
    const TileCacheMetadata cached{
        100, 1900, "\"old-etag\"", "Wed, 01 Jan 2025 00:00:00 GMT"};

    const TileDownload download =
        source.Download({0, 0, 0}, &cached, cancellation);

    EXPECT_EQ(
        download.metadata.expiresAt - download.metadata.storedAt, 1800);
    EXPECT_EQ(download.metadata.etag, "\"fresh-etag\"");
    EXPECT_EQ(download.metadata.lastModified,
              "Thu, 02 Jan 2025 00:00:00 GMT");
}

TEST(TileSource, DecodesPaletteAndGrayscaleAlphaPngPixels)
{
    auto client = std::make_shared<MockHttpClient>();
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);

    const auto palette = source.Decode(PalettePngBytes());
    ASSERT_NE(palette, nullptr);
    EXPECT_EQ(
        palette->rgba,
        (std::vector<std::uint8_t>{10, 20, 30, 40, 50, 60, 70, 80}));

    const auto grayscale = source.Decode(GrayscaleAlphaPngBytes());
    ASSERT_NE(grayscale, nullptr);
    EXPECT_EQ(
        grayscale->rgba,
        (std::vector<std::uint8_t>{11, 11, 11, 33, 22, 22, 22, 44}));

    const auto transparent = source.Decode(TransparentGrayscalePngBytes());
    ASSERT_NE(transparent, nullptr);
    EXPECT_EQ(transparent->rgba[3], 0);
    EXPECT_EQ(transparent->rgba[7], 255);
}

TEST(TileSource, RejectsVrtAndOversizedEncodedPayloads)
{
    auto client = std::make_shared<MockHttpClient>();
    TileSource source(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), client);
    const std::string vrt =
        "<VRTDataset rasterXSize=\"1\" rasterYSize=\"1\"/>";
    const auto* vrtBytes =
        reinterpret_cast<const std::uint8_t*>(vrt.data());
    EXPECT_THROW(
        (void)source.Decode({vrtBytes, vrt.size()}),
        CoreError);

    const std::vector<std::uint8_t> oversized(
        16 * 1024 * 1024 + 1, 0);
    EXPECT_THROW(
        (void)source.Decode(oversized),
        InvalidArgument);
}

TEST(TileManager, DownloadsOnceForDuplicateRequests)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    const ScopedLogHandlerReset logHandlerReset;
    GdalEnvironment::SetLogHandler(
        [](LogLevel, std::string_view)
        {
            throw std::runtime_error("test logger failure");
        });
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), Options(), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};

    client->block = true;
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    while (client->calls == 0)
        std::this_thread::yield();
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    client->release = true;

    ASSERT_TRUE(waiter.Wait(2));
    EXPECT_EQ(client->calls, 1);
    EXPECT_TRUE(manager.IsIdle());
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Downloaded);
}

TEST(TileManager, ReportsFailureSuppressionAsSkipped)
{
    auto client = std::make_shared<MockHttpClient>();
    client->fail = true;
    std::mutex diagnosticMutex;
    std::vector<std::string> diagnostics;
    TileManagerOptions options = Options();
    options.diagnosticCallback =
        [&diagnosticMutex, &diagnostics](const std::string_view message)
        {
            const std::lock_guard lock(diagnosticMutex);
            diagnostics.emplace_back(message);
        };
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options,
        client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};
    const auto callback = [&waiter](const TileRequestResult& result)
    {
        waiter.Receive(result);
    };

    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1), callback);
    ASSERT_TRUE(waiter.Wait(1));
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1), callback);
    ASSERT_TRUE(waiter.Wait(2));

    std::lock_guard lock(diagnosticMutex);
    EXPECT_TRUE(std::any_of(
        diagnostics.begin(), diagnostics.end(),
        [](const std::string& message)
        {
            return message.find(": skipped: Request skipped because") !=
                   std::string::npos;
        }));
    EXPECT_TRUE(std::none_of(
        diagnostics.begin(), diagnostics.end(),
        [](const std::string& message)
        {
            return message.find("failed: Request skipped because") !=
                   std::string::npos;
        }));
}

TEST(TileManager, ReusesMemoryAndPersistentDiskCaches)
{
    const test::TempDirectory directory;
    const auto cachePath = directory.Path() / "tiles.sqlite";
    auto firstClient = std::make_shared<MockHttpClient>();
    firstClient->bytes = PngBytes();
    ResultWaiter firstWaiter;
    {
        TileManager manager(
            TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
            Options(cachePath), firstClient);
        const TileRequest request{{0, 0, 0}, 0.0};
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&firstWaiter](const TileRequestResult& result) { firstWaiter.Receive(result); });
        ASSERT_TRUE(firstWaiter.Wait(1));
    }

    auto secondClient = std::make_shared<MockHttpClient>();
    TileManager reopened(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(cachePath), secondClient);
    ResultWaiter secondWaiter;
    const TileRequest request{{0, 0, 0}, 0.0};
    reopened.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&secondWaiter](const TileRequestResult& result) { secondWaiter.Receive(result); });

    ASSERT_TRUE(secondWaiter.Wait(1));
    EXPECT_EQ(secondClient->calls, 0);
    EXPECT_EQ(secondWaiter.At(0).state, TileRequestState::DiskCacheHit);
}

namespace
{
    class CountingHttpClient final : public TileHttpClient
    {
    public:
        explicit CountingHttpClient(std::shared_ptr<TileHttpClient> inner)
            : _inner(std::move(inner))
        {
        }

        [[nodiscard]] TileHttpResponse Get(
            const TileHttpRequest& request,
            const TileCancellationToken& cancellationToken) override
        {
            ++calls;
            if (!_inner)
                throw CoreError("Unexpected network request: " + request.url);
            TileHttpResponse response = _inner->Get(request, cancellationToken);
            lastStatusCode = response.statusCode;
            return response;
        }

        std::atomic<int> calls{0};
        std::atomic<int> lastStatusCode{0};

    private:
        std::shared_ptr<TileHttpClient> _inner;
    };
}

// Contacts tile.openstreetmap.org, so it is opt-in: offline machines, CI
// firewalls, and OSM rate limiting must not fail the default test run.
TEST(TileManager, DownloadsAndCachesALiveOpenStreetMapTile)
{
    const char* enabled = std::getenv("MWG_RUN_NETWORK_TILE_TESTS");
    if (enabled == nullptr || std::string(enabled) != "1")
        GTEST_SKIP() << "Set MWG_RUN_NETWORK_TILE_TESTS=1 to enable live tile tests.";

    GdalEnvironment::Initialize();
    const test::TempDirectory directory;
    const auto cachePath = directory.Path() / "osm-live.sqlite";
    TileManagerOptions options;
    options.workerCount = 1;
    options.diskCachePath = cachePath;
    constexpr auto kNetworkTimeout = std::chrono::seconds(30);
    constexpr char kUserAgent[] =
        "MapWinGIS6.Tests/1.0 (+https://github.com/MapWindow/MapWinGIS6)";
    const TileRequest request{{0, 0, 0}, 0.0};
    std::vector<std::uint8_t> downloadedRgba;

    {
        auto client = std::make_shared<CountingHttpClient>(
            std::make_shared<WinHttpTileClient>());
        TileManager manager(
            TileProvider::OpenStreetMap(kUserAgent), options, client);

        ResultWaiter download;
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&download](const TileRequestResult& result) { download.Receive(result); });
        ASSERT_TRUE(download.Wait(1, kNetworkTimeout));
        const TileRequestResult downloaded = download.At(0);
        ASSERT_EQ(downloaded.state, TileRequestState::Downloaded)
            << "HTTP " << client->lastStatusCode << ": " << downloaded.error;
        EXPECT_EQ(client->calls, 1);
        EXPECT_EQ(client->lastStatusCode, 200);
        EXPECT_TRUE(downloaded.cacheable);
        ASSERT_NE(downloaded.image, nullptr);
        EXPECT_EQ(downloaded.image->width, 256U);
        EXPECT_EQ(downloaded.image->height, 256U);
        EXPECT_EQ(downloaded.image->rgba.size(), 256U * 256U * 4U);
        downloadedRgba = downloaded.image->rgba;

        ResultWaiter memory;
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&memory](const TileRequestResult& result) { memory.Receive(result); });
        ASSERT_TRUE(memory.Wait(1));
        EXPECT_EQ(memory.At(0).state, TileRequestState::MemoryCacheHit);
        EXPECT_EQ(client->calls, 1);
    }

    ASSERT_TRUE(std::filesystem::exists(cachePath));
    auto offline = std::make_shared<CountingHttpClient>(nullptr);
    TileManager reopened(
        TileProvider::OpenStreetMap(kUserAgent), options, offline);
    ResultWaiter disk;
    reopened.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&disk](const TileRequestResult& result) { disk.Receive(result); });
    ASSERT_TRUE(disk.Wait(1));
    EXPECT_EQ(disk.At(0).state, TileRequestState::DiskCacheHit) << disk.At(0).error;
    EXPECT_EQ(offline->calls, 0);
    ASSERT_NE(disk.At(0).image, nullptr);
    EXPECT_EQ(disk.At(0).image->rgba, downloadedRgba);
}

TEST(TileManager, DownloadsWhenAutomaticDiskCacheCannotOpen)
{
    const test::TempDirectory directory;
    const auto cachePath = directory.Path() / "corrupt.sqlite";
    {
        std::ofstream output(cachePath, std::ios::binary);
        output << "not a SQLite database";
    }
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(cachePath),
        client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};

    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });

    ASSERT_TRUE(waiter.Wait(1));
    EXPECT_EQ(client->calls, 1);
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Downloaded);
    ASSERT_NE(waiter.At(0).image, nullptr);

    ASSERT_TRUE(std::filesystem::remove(cachePath));
    EXPECT_NO_THROW(manager.ClearCache());
    ResultWaiter retryWaiter;
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&retryWaiter](
            const TileRequestResult& result)
        {
            retryWaiter.Receive(result);
        });
    ASSERT_TRUE(retryWaiter.Wait(1));
    EXPECT_EQ(client->calls, 2);
    EXPECT_EQ(
        retryWaiter.At(0).state,
        TileRequestState::Downloaded);

    auto cacheClient = std::make_shared<MockHttpClient>();
    TileManager reopened(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(cachePath),
        cacheClient);
    ResultWaiter cacheWaiter;
    reopened.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&cacheWaiter](
            const TileRequestResult& result)
        {
            cacheWaiter.Receive(result);
        });
    ASSERT_TRUE(cacheWaiter.Wait(1));
    EXPECT_EQ(cacheClient->calls, 0);
    EXPECT_EQ(
        cacheWaiter.At(0).state,
        TileRequestState::DiskCacheHit);
}

TEST(TileManager, RefreshesExpiredDiskEntries)
{
    const test::TempDirectory directory;
    const auto cachePath = directory.Path() / "tiles.sqlite";
    auto png = PngBytes();
    {
        TileDiskCache cache(cachePath, 4096);
        cache.Put(
            {"openstreetmap", {0, 0, 0}},
            png,
            {1, 2, "\"old-etag\"", ""});
    }

    auto client = std::make_shared<MockHttpClient>();
    client->bytes = std::move(png);
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(cachePath), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });

    ASSERT_TRUE(waiter.Wait(1));
    EXPECT_EQ(client->calls, 1);
    EXPECT_EQ(client->lastRequest.ifNoneMatch, "\"old-etag\"");
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Downloaded);
}

TEST(TileManager, RequestsVisibleTilesWithCenterPriority)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    TileManagerOptions options = Options();
    options.workerCount = 1;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options, client);
    ResultWaiter waiter;

    manager.RequestVisibleTiles(
        2, {-10000000.0, -10000000.0, 10000000.0, 10000000.0},
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });

    ASSERT_TRUE(waiter.Wait(4));
    EXPECT_EQ(client->calls, 4);
    EXPECT_TRUE(manager.IsIdle());
}

TEST(TileManager, CancellationDiscardsInFlightCompletion)
{
    auto client = std::make_shared<MockHttpClient>();
    client->block = true;
    client->bytes = PngBytes();
    std::vector<std::string> diagnostics;
    ResultWaiter waiter;
    TileManagerOptions options = Options();
    options.diagnosticCallback =
        [&diagnostics](const std::string_view message)
        {
            diagnostics.emplace_back(message);
        };
    {
        TileManager manager(
            TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), options, client);
        const TileRequest request{{0, 0, 0}, 0.0};
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
        while (client->calls == 0)
            std::this_thread::yield();

        manager.CancelAll();
        client->release = true;

        EXPECT_TRUE(manager.IsIdle());
    }
    EXPECT_EQ(waiter.Count(), 0u);
    EXPECT_TRUE(std::none_of(
        diagnostics.begin(), diagnostics.end(),
        [](const std::string& message)
        {
            return message.find(": failed") != std::string::npos;
        }));
}

TEST(TileManager, CancellationPreservesOtherInFlightRequests)
{
    auto client = std::make_shared<MockHttpClient>();
    client->block = true;
    client->bytes = PngBytes();
    TileManagerOptions options = Options();
    options.workerCount = 2;
    ResultWaiter waiter;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options,
        client);
    const std::array<TileRequest, 2> requests{
        TileRequest{{0, 0, 0}, 0.0},
        TileRequest{{1, 1, 0}, 0.0}};
    manager.RequestTiles(
        requests,
        [&waiter](const TileRequestResult& result)
        {
            waiter.Receive(result);
        });
    while (client->calls < 2)
    {
        std::this_thread::yield();
    }

    const std::array<TileKey, 1> cancelled{
        TileKey{"openstreetmap", {0, 0, 0}}};
    manager.CancelTiles(cancelled);
    client->release = true;

    ASSERT_TRUE(waiter.Wait(1));
    EXPECT_EQ(waiter.At(0).key.coordinate.column, 1);
    EXPECT_TRUE(manager.IsIdle());
    EXPECT_EQ(waiter.Count(), 1u);
}

TEST(TileManager, SuppressesRepeatedRequestsForRecentFailures)
{
    auto client = std::make_shared<MockHttpClient>();
    client->fail = true;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), Options(), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
        ASSERT_TRUE(waiter.Wait(static_cast<std::size_t>(attempt + 1)));
    }

    EXPECT_EQ(client->calls, 1);
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Failed);
    EXPECT_EQ(waiter.At(1).state, TileRequestState::Failed);
}

TEST(TileManager, DoesNotCacheNoStoreResponses)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->next.cacheControl = "no-store";
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"), Options(), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
        ASSERT_TRUE(waiter.Wait(static_cast<std::size_t>(attempt + 1)));
    }

    EXPECT_EQ(client->calls, 2);
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Downloaded);
    EXPECT_EQ(waiter.At(1).state, TileRequestState::Downloaded);
    EXPECT_FALSE(waiter.At(0).cacheable);
    EXPECT_FALSE(waiter.At(1).cacheable);
}

TEST(TileManager, DoesNotKeepExpiredTilesInMemory)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    client->next.cacheControl = "max-age=0";
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        manager.RequestTiles(
            std::span<const TileRequest>(&request, 1),
            [&waiter](const TileRequestResult& result)
            { waiter.Receive(result); });
        ASSERT_TRUE(waiter.Wait(static_cast<std::size_t>(attempt + 1)));
    }

    EXPECT_EQ(client->calls, 2);
    EXPECT_EQ(waiter.At(1).state, TileRequestState::Downloaded);
}

TEST(TileManager, FallsBackToNetworkForUndecodableDiskEntries)
{
    const test::TempDirectory directory;
    const auto cachePath = directory.Path() / "tiles.sqlite";
    {
        TileDiskCache cache(cachePath, 4096);
        const auto now =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        cache.Put(
            {"openstreetmap", {0, 0, 0}},
            std::vector<std::uint8_t>{1, 2, 3},
            {now, now + 3600, "\"bad-etag\"", ""});
    }

    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(cachePath), client);
    ResultWaiter waiter;
    const TileRequest request{{0, 0, 0}, 0.0};
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });

    ASSERT_TRUE(waiter.Wait(1));
    EXPECT_EQ(client->calls, 1);
    EXPECT_TRUE(client->lastRequest.ifNoneMatch.empty());
    EXPECT_EQ(waiter.At(0).state, TileRequestState::Downloaded);
}

TEST(TileManager, UpdatingQueuedPriorityMovesADuplicateForward)
{
    auto client = std::make_shared<MockHttpClient>();
    client->block = true;
    client->bytes = PngBytes();
    TileManagerOptions options = Options();
    options.workerCount = 1;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options, client);
    ResultWaiter waiter;
    const TileRequest blocking{{0, 0, 0}, 0.0};
    const TileRequest target{{1, 0, 0}, 10.0};
    const TileRequest competitor{{1, 1, 1}, 5.0};
    const TileRequest reprioritized{{1, 0, 0}, 1.0};

    manager.RequestTiles(
        std::span<const TileRequest>(&blocking, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    while (client->calls == 0)
        std::this_thread::yield();
    manager.RequestTiles(
        std::span<const TileRequest>(&target, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    manager.RequestTiles(
        std::span<const TileRequest>(&competitor, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    manager.RequestTiles(
        std::span<const TileRequest>(&reprioritized, 1),
        [&waiter](const TileRequestResult& result) { waiter.Receive(result); });
    client->release = true;

    ASSERT_TRUE(waiter.Wait(4));
    ASSERT_EQ(client->requestedUrls.size(), 3u);
    EXPECT_NE(
        client->requestedUrls[1].find("/1/0/0.png"),
        std::string::npos);
    EXPECT_NE(
        client->requestedUrls[2].find("/1/1/1.png"),
        std::string::npos);
}

TEST(TileManager, CancellationFromFirstCallbackSuppressesRemainingCallbacks)
{
    auto client = std::make_shared<MockHttpClient>();
    client->block = true;
    client->bytes = PngBytes();
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        Options(), client);
    const TileRequest request{{0, 0, 0}, 0.0};
    std::atomic_int firstCallbacks{0};
    std::atomic_int secondCallbacks{0};

    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&)
        {
            ++firstCallbacks;
            const TileKey key{"openstreetmap", request.coordinate};
            manager.CancelTiles(std::span<const TileKey>(&key, 1));
        });
    while (client->calls == 0)
        std::this_thread::yield();
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&) { ++secondCallbacks; });
    client->release = true;

    for (int attempt = 0; attempt < 100 && firstCallbacks == 0; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(firstCallbacks, 1);
    EXPECT_EQ(secondCallbacks, 0);
}

TEST(TileManager, CancellingDuringCallbackDispatchSuppressesExtractedCompletion)
{
    auto client = std::make_shared<MockHttpClient>();
    client->targetFragment = "/1/1/0.png";
    client->bytes = PngBytes();
    std::atomic_bool firstStarted{false};
    std::atomic_bool releaseFirst{false};
    std::atomic_int secondCallbacks{0};
    TileManagerOptions options = Options();
    options.workerCount = 2;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options,
        client);
    const std::array<TileRequest, 2> requests{
        TileRequest{{0, 0, 0}, 0.0},
        TileRequest{{1, 1, 0}, 0.0}};
    manager.RequestTiles(
        std::span<const TileRequest>(&requests[0], 1),
        [&](const TileRequestResult&)
        {
            firstStarted = true;
            while (!releaseFirst)
            {
                std::this_thread::yield();
            }
        });
    manager.RequestTiles(
        std::span<const TileRequest>(&requests[1], 1),
        [&](const TileRequestResult&) { ++secondCallbacks; });
    while (!firstStarted)
    {
        std::this_thread::yield();
    }
    client->releaseTarget = true;
    bool extracted = false;
    for (int attempt = 0; attempt < 500; ++attempt)
    {
        if (manager.PendingCount() == 0)
        {
            extracted = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (extracted)
    {
        const TileKey secondKey{"openstreetmap", requests[1].coordinate};
        manager.CancelTiles(std::span<const TileKey>(&secondKey, 1));
    }
    releaseFirst = true;

    ASSERT_TRUE(extracted);
    EXPECT_TRUE(manager.IsIdle());
    EXPECT_EQ(secondCallbacks, 0);
}

TEST(TileManager, CancelsAllLiveRequestsForAReusedKey)
{
    auto client = std::make_shared<MockHttpClient>();
    client->block = true;
    client->bytes = PngBytes();
    std::atomic_bool firstStarted{false};
    std::atomic_bool releaseFirst{false};
    std::atomic_int secondOldCallbacks{0};
    std::atomic_int newRequestCallbacks{0};
    TileManagerOptions options = Options();
    options.workerCount = 2;
    TileManager manager(
        TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
        options,
        client);
    const TileRequest request{{0, 0, 0}, 0.0};
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&)
        {
            firstStarted = true;
            while (!releaseFirst)
            {
                std::this_thread::yield();
            }
        });
    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&) { ++secondOldCallbacks; });
    while (client->calls == 0)
    {
        std::this_thread::yield();
    }
    client->release = true;
    while (!firstStarted)
    {
        std::this_thread::yield();
    }

    manager.RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&) { ++newRequestCallbacks; });
    bool extracted = false;
    for (int attempt = 0; attempt < 500; ++attempt)
    {
        if (manager.PendingCount() == 0)
        {
            extracted = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (extracted)
    {
        const TileKey key{"openstreetmap", request.coordinate};
        manager.CancelTiles(std::span<const TileKey>(&key, 1));
    }
    releaseFirst = true;

    ASSERT_TRUE(extracted);
    EXPECT_TRUE(manager.IsIdle());
    EXPECT_EQ(secondOldCallbacks, 0);
    EXPECT_EQ(newRequestCallbacks, 0);
}

TEST(TileManager, CanBeDestroyedFromAWorkerCallback)
{
    auto client = std::make_shared<MockHttpClient>();
    client->bytes = PngBytes();
    std::unique_ptr<TileManager> manager =
        std::make_unique<TileManager>(
            TileProvider::OpenStreetMap("MapWinGIS6.Tests/1.0"),
            Options(), client);
    const TileRequest request{{0, 0, 0}, 0.0};
    std::atomic_bool destroyed{false};

    manager->RequestTiles(
        std::span<const TileRequest>(&request, 1),
        [&](const TileRequestResult&)
        {
            manager.reset();
            destroyed = true;
        });

    for (int attempt = 0; attempt < 500 && !destroyed; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_TRUE(destroyed.load());
    EXPECT_EQ(manager, nullptr);
}

// SPDX-License-Identifier: MPL-2.0

/**
 * @file GdalEventSource.h
 * @brief Declares owner-thread dispatch and COM event delivery for GDAL work.
 *
 * Owns the operation dispatcher and its message window, and invokes
 * connection-point sinks for progress and completion notifications.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <atlbase.h>
#include <atlcom.h>

#include "GdalDispatchWindow.h"
#include "GdalOperationDispatcher.h"

#include <atlctl.h>

namespace mwg::activex
{
    namespace testing
    {
        class MapWinGISControlTestAccess;
    }

    class GdalEventSource final
    {
        friend class testing::MapWinGISControlTestAccess;

    public:
        using CompletionCallback = void(*)(void*, std::uint64_t) noexcept;

        GdalEventSource(
            ATL::CComDynamicUnkArray& sinks,
            GdalDispatchWindow::Callback callback,
            void* context);
        ~GdalEventSource();

        GdalEventSource(const GdalEventSource&) = delete;
        GdalEventSource& operator=(const GdalEventSource&) = delete;

        [[nodiscard]] HRESULT EnsureDispatchWindow() noexcept;
        [[nodiscard]] std::uint64_t Begin(
            std::string algorithmPath,
            std::vector<std::string> arguments);
        [[nodiscard]] std::uint64_t BeginWork(
            GdalOperationDispatcher::WorkCallback work);
        [[nodiscard]] GdalCancelResult Cancel(std::uint64_t operationId) noexcept;
        [[nodiscard]] GdalOperationLookup GetResult(
            std::uint64_t operationId) const;
        [[nodiscard]] GdalOperationLookup GetResultForDelivery(
            std::uint64_t operationId) const;
        void UpdateCompletedResult(
            std::uint64_t operationId,
            GdalOperationSnapshot result);
        [[nodiscard]] GdalOperationLookup End(std::uint64_t operationId);
        void SetCompletionCallback(
            CompletionCallback callback,
            void* context) noexcept;
        void RecordCallbackError(
            std::uint64_t operationId,
            HRESULT result) noexcept;
        void OnSize() noexcept;
        void OnDestroy() noexcept;
        [[nodiscard]] LRESULT OnDispatch(BOOL& handled);
        void Close() noexcept;
        void Shutdown() noexcept;
        [[nodiscard]] HRESULT Reactivate() noexcept;

    private:
        static bool PostDispatchMessage(void* window) noexcept;
        static void UnlockActiveXModule(void*) noexcept;
        void DestroyDispatchWindow() noexcept;
        void ArmRetryTimer() noexcept;
        void UpdateRetryTimer() noexcept;
        [[nodiscard]] HRESULT FireProgress(
            const GdalOperationNotification& notification,
            std::uint64_t generation);
        [[nodiscard]] HRESULT FireCompleted(
            std::uint64_t operationId,
            std::uint64_t generation);
        [[nodiscard]] HRESULT FireEvent(
            DISPID eventId,
            DISPPARAMS& parameters,
            std::uint64_t operationId,
            std::uint64_t generation);

        GdalOperationDispatcher _dispatcher;
        ATL::CComDynamicUnkArray& _sinks;
        GdalDispatchWindow::Callback _dispatchCallback = nullptr;
        void* _dispatchContext = nullptr;
        CompletionCallback _completionCallback = nullptr;
        void* _completionContext = nullptr;
        std::shared_ptr<GdalDispatchWindow> _dispatchWindow;
        bool _dispatching = false;
        bool _redispatchRequested = false;
        bool _dispatchWindowDestroyPending = false;
        bool _closing = false;
    };
}

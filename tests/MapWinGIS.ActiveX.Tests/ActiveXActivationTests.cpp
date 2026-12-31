// SPDX-License-Identifier: MPL-2.0

/**
 * @file ActiveXActivationTests.cpp
 * @brief Tests COM activation, view rendering, and the hosted control lifecycle.
 */
#include <Windows.h>
#include <atlbase.h>
#include <atlhost.h>
#include <objbase.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <cwchar>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gdal_priv.h>
#include <gdalalgorithm.h>

#include "MapWinGIS.ActiveX_i.h"
#include "InteractionCursors.h"
#include "MapWinGISControlTestAccess.h"
#include "DllInstallScope.h"
#include "GdalDispatchWindow.h"
#include "TestData.h"
#include "mapwingis/gdal/GdalAlgorithmRunner.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/map/MapView.h"
#include "mapwingis/map/Viewport.h"
#include "mapwingis/vector/VectorDataset.h"

namespace
{
    using Microsoft::WRL::ComPtr;
    using VectorPreparationHook = void(*)(void*, bool) noexcept;
    using VectorPreparationHookSetter =
        void(__cdecl*)(VectorPreparationHook, void*) noexcept;
    using ResultMarshallingFailureSetter =
        void(__cdecl*)(UINT, HRESULT) noexcept;

    template <std::size_t N>
    [[nodiscard]] FARPROC GetTestHookAddress(
        const HMODULE module,
        const char (&name)[N]) noexcept
    {
        FARPROC address = ::GetProcAddress(module, name);
        if (address != nullptr)
        {
            return address;
        }

        char decoratedName[N + 1]{};
        decoratedName[0] = '_';
        for (std::size_t index = 0; index < N; ++index)
        {
            decoratedName[index + 1] = name[index];
        }
        return ::GetProcAddress(module, decoratedName);
    }

    class ScopedShiftKey
    {
    public:
        ScopedShiftKey()
        {
            if (::GetKeyboardState(_previous.data()) == FALSE)
            {
                return;
            }
            auto shifted = _previous;
            shifted[VK_SHIFT] |= 0x80;
            _valid = ::SetKeyboardState(shifted.data()) != FALSE;
        }

        ~ScopedShiftKey()
        {
            if (_valid)
            {
                (void)::SetKeyboardState(_previous.data());
            }
        }

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _valid;
        }

    private:
        std::array<BYTE, 256> _previous{};
        bool _valid = false;
    };

    [[nodiscard]] std::string ToUtf8(const std::filesystem::path& path)
    {
        const std::u8string utf8 = path.u8string();
        return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
    }

    class TestPropertyBag :
        public ATL::CComObjectRootEx<ATL::CComSingleThreadModel>,
        public IPropertyBag
    {
    public:
        BEGIN_COM_MAP(TestPropertyBag)
            COM_INTERFACE_ENTRY(IPropertyBag)
        END_COM_MAP()

        STDMETHOD(Read)(LPCOLESTR name, VARIANT* value, IErrorLog*) override
        {
            if (name == nullptr || value == nullptr)
            {
                return E_POINTER;
            }
            const auto found = _values.find(name);
            if (found == _values.end())
            {
                return E_INVALIDARG;
            }
            return ::VariantCopy(value, const_cast<VARIANT*>(
                static_cast<const VARIANT*>(&found->second)));
        }

        STDMETHOD(Write)(LPCOLESTR name, VARIANT* value) override
        {
            if (name == nullptr || value == nullptr)
            {
                return E_POINTER;
            }
            try
            {
                _values.insert_or_assign(name, ATL::CComVariant(*value));
                return S_OK;
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
        }

    private:
        std::map<std::wstring, ATL::CComVariant, std::less<>> _values;
    };

    class GdalEventSink final : public IDispatch
    {
    public:
        struct LayerEvent
        {
            DISPID eventId;
            LONGLONG layerId = 0;
            LONG firstPosition = 0;
            LONG secondPosition = 0;
            VARIANT_BOOL visible = VARIANT_FALSE;
        };

        using ProgressCallback = HRESULT(*)(void*, LONGLONG);
        using CompletionCallback = HRESULT(*)(void*, LONGLONG);
        using LayerEventCallback = HRESULT(*)(void*, DISPID);

        HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID interfaceId,
            void** result) override
        {
            if (result == nullptr)
            {
                return E_POINTER;
            }
            *result = nullptr;
            if (IsEqualIID(interfaceId, IID_IUnknown) ||
                IsEqualIID(interfaceId, IID_IDispatch) ||
                IsEqualIID(interfaceId, __uuidof(IMapWinGISControlEvents)))
            {
                *result = static_cast<IDispatch*>(this);
                AddRef();
                return S_OK;
            }
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return ++_references;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG remaining = --_references;
            if (remaining == 0)
            {
                delete this;
            }
            return remaining;
        }

        HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) override
        {
            if (count == nullptr)
            {
                return E_POINTER;
            }
            *count = 0;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetTypeInfo(
            UINT,
            LCID,
            ITypeInfo**) override
        {
            return E_NOTIMPL;
        }

        HRESULT STDMETHODCALLTYPE GetIDsOfNames(
            REFIID,
            LPOLESTR*,
            UINT,
            LCID,
            DISPID*) override
        {
            return DISP_E_UNKNOWNNAME;
        }

        HRESULT STDMETHODCALLTYPE Invoke(
            DISPID memberId,
            REFIID,
            LCID,
            WORD,
            DISPPARAMS* parameters,
            VARIANT*,
            EXCEPINFO*,
            UINT*) override
        {
            if (parameters == nullptr ||
                (parameters->cArgs != 0 && parameters->rgvarg == nullptr))
            {
                return E_INVALIDARG;
            }

            if ((memberId == 1 && parameters->cArgs != 3) ||
                (memberId == 2 && parameters->cArgs != 1) ||
                ((memberId == 3 || memberId == 4) && parameters->cArgs != 2) ||
                (memberId == 5 && parameters->cArgs != 3) ||
                (memberId == 6 && parameters->cArgs != 2) ||
                ((memberId == 7 || memberId == 9) &&
                 parameters->cArgs != 1) ||
                (memberId == 8 && parameters->cArgs != 0))
            {
                return E_INVALIDARG;
            }

            const LONGLONG operationId =
                memberId == 1 ? parameters->rgvarg[2].llVal :
                memberId == 2 ? parameters->rgvarg[0].llVal :
                0;
            ProgressCallback progressCallback = nullptr;
            void* progressContext = nullptr;
            CompletionCallback completionCallback = nullptr;
            void* completionContext = nullptr;
            LayerEventCallback layerEventCallback = nullptr;
            void* layerEventContext = nullptr;
            {
                std::lock_guard lock(_mutex);
                _ownerThread = std::this_thread::get_id();
                try
                {
                    if (memberId == 1)
                    {
                        _progressOperations.push_back(operationId);
                    }
                    else if (memberId == 2)
                    {
                        _completedOperations.push_back(operationId);
                    }
                    else if (memberId >= 3 && memberId <= 9)
                    {
                        LayerEvent event{memberId};
                        if (memberId != 8)
                        {
                            event.layerId =
                                parameters->rgvarg[parameters->cArgs - 1].llVal;
                        }
                        if (memberId == 3 || memberId == 4)
                        {
                            event.firstPosition = parameters->rgvarg[0].lVal;
                        }
                        else if (memberId == 5)
                        {
                            event.firstPosition = parameters->rgvarg[1].lVal;
                            event.secondPosition = parameters->rgvarg[0].lVal;
                        }
                        else if (memberId == 6)
                        {
                            event.visible = parameters->rgvarg[0].boolVal;
                        }
                        _layerEvents.push_back(event);
                    }
                    else
                    {
                        return DISP_E_MEMBERNOTFOUND;
                    }
                }
                catch (const std::bad_alloc&)
                {
                    return E_OUTOFMEMORY;
                }
                progressCallback = _progressCallback;
                progressContext = _progressContext;
                completionCallback = _completionCallback;
                completionContext = _completionContext;
                layerEventCallback = _layerEventCallback;
                layerEventContext = _layerEventContext;
            }
            if (memberId == 1 && progressCallback != nullptr)
            {
                return progressCallback(progressContext, operationId);
            }
            if (memberId == 2 && completionCallback != nullptr)
            {
                return completionCallback(completionContext, operationId);
            }
            if (memberId >= 3 && memberId <= 9 &&
                layerEventCallback != nullptr)
            {
                return layerEventCallback(layerEventContext, memberId);
            }
            return S_OK;
        }

        void SetProgressCallback(
            const ProgressCallback callback,
            void* const context) noexcept
        {
            std::lock_guard lock(_mutex);
            _progressCallback = callback;
            _progressContext = context;
        }

        void SetCompletionCallback(
            const CompletionCallback callback,
            void* const context) noexcept
        {
            std::lock_guard lock(_mutex);
            _completionCallback = callback;
            _completionContext = context;
        }

        void SetLayerEventCallback(
            const LayerEventCallback callback,
            void* const context) noexcept
        {
            std::lock_guard lock(_mutex);
            _layerEventCallback = callback;
            _layerEventContext = context;
        }

        [[nodiscard]] bool HasCompleted(const LONGLONG operationId) const
        {
            std::lock_guard lock(_mutex);
            return std::find(
                _completedOperations.begin(),
                _completedOperations.end(),
                operationId) != _completedOperations.end();
        }

        [[nodiscard]] std::size_t CompletionCount(const LONGLONG operationId) const
        {
            std::lock_guard lock(_mutex);
            return static_cast<std::size_t>(std::count(
                _completedOperations.begin(),
                _completedOperations.end(),
                operationId));
        }

        [[nodiscard]] std::size_t ProgressCount(const LONGLONG operationId) const
        {
            std::lock_guard lock(_mutex);
            return static_cast<std::size_t>(std::count(
                _progressOperations.begin(),
                _progressOperations.end(),
                operationId));
        }

        [[nodiscard]] bool HasProgress(const LONGLONG operationId) const
        {
            std::lock_guard lock(_mutex);
            return std::find(
                _progressOperations.begin(),
                _progressOperations.end(),
                operationId) != _progressOperations.end();
        }

        [[nodiscard]] bool WasDeliveredOn(
            const std::thread::id threadId) const
        {
            std::lock_guard lock(_mutex);
            return _ownerThread == threadId;
        }

        [[nodiscard]] std::vector<LayerEvent> LayerEvents() const
        {
            std::lock_guard lock(_mutex);
            return _layerEvents;
        }

    private:
        std::atomic<ULONG> _references{1};
        mutable std::mutex _mutex;
        std::thread::id _ownerThread;
        std::vector<LONGLONG> _progressOperations;
        std::vector<LONGLONG> _completedOperations;
        std::vector<LayerEvent> _layerEvents;
        ProgressCallback _progressCallback = nullptr;
        void* _progressContext = nullptr;
        CompletionCallback _completionCallback = nullptr;
        void* _completionContext = nullptr;
        LayerEventCallback _layerEventCallback = nullptr;
        void* _layerEventContext = nullptr;
    };

    struct VectorLoadCompletionObservation final
    {
        IMapWinGISControl5* control = nullptr;
        HRESULT layerCountResult = E_FAIL;
        HRESULT featureCountResult = E_FAIL;
        LONG layerCount = -1;
        LONGLONG featureCount = -1;

        static HRESULT Observe(void* const context, LONGLONG)
        {
            auto& observation =
                *static_cast<VectorLoadCompletionObservation*>(context);
            observation.layerCountResult =
                observation.control->get_LayerCount(&observation.layerCount);
            observation.featureCountResult =
                observation.control->get_FeatureCount(&observation.featureCount);
            return S_OK;
        }
    };

    class ScopedEvent final
    {
    public:
        ScopedEvent() noexcept
            : _handle(CreateEventW(nullptr, TRUE, FALSE, nullptr))
        {
        }

        ~ScopedEvent()
        {
            if (_handle != nullptr)
            {
                CloseHandle(_handle);
            }
        }

        ScopedEvent(const ScopedEvent&) = delete;
        ScopedEvent& operator=(const ScopedEvent&) = delete;

        [[nodiscard]] bool IsValid() const noexcept { return _handle != nullptr; }
        [[nodiscard]] HANDLE Get() const noexcept { return _handle; }

        [[nodiscard]] bool Signal() const noexcept
        {
            return _handle != nullptr && SetEvent(_handle) != FALSE;
        }

        [[nodiscard]] bool Wait(const DWORD timeout) const noexcept
        {
            return _handle != nullptr &&
                WaitForSingleObject(_handle, timeout) == WAIT_OBJECT_0;
        }

    private:
        HANDLE _handle = nullptr;
    };

    class NestedDispatchBarrier final
    {
    public:
        ~NestedDispatchBarrier()
        {
            static_cast<void>(_sinkEntered.Signal());
            static_cast<void>(_wakePosted.Signal());
            static_cast<void>(_allowFinish.Signal());
            if (_started.load(std::memory_order_acquire))
            {
                static_cast<void>(_workerFinished.Wait(10000));
            }
        }

        void MarkStarted() noexcept
        {
            _started.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool WaitForSinkEntered() const noexcept
        {
            return _sinkEntered.Wait(10000);
        }

        [[nodiscard]] bool WaitForWakePosted() const noexcept
        {
            return _wakePosted.Wait(10000);
        }

        [[nodiscard]] bool WaitForCompletionDelivery() const noexcept
        {
            return _allowFinish.Wait(10000);
        }

        [[nodiscard]] bool SignalSinkEntered() const noexcept
        {
            return _sinkEntered.Signal();
        }

        [[nodiscard]] bool SignalWakePosted() const noexcept
        {
            return _wakePosted.Signal();
        }

        [[nodiscard]] bool SignalAllowFinish() const noexcept
        {
            return _allowFinish.Signal();
        }

        [[nodiscard]] bool SignalWorkerFinished() const noexcept
        {
            return _workerFinished.Signal();
        }

        void RecordNestedDispatch() noexcept
        {
            _nestedDispatchCount.fetch_add(1, std::memory_order_relaxed);
        }

        [[nodiscard]] int NestedDispatchCount() const noexcept
        {
            return _nestedDispatchCount.load(std::memory_order_relaxed);
        }

    private:
        ScopedEvent _sinkEntered;
        ScopedEvent _wakePosted;
        ScopedEvent _allowFinish;
        ScopedEvent _workerFinished;
        std::atomic_bool _started{false};
        std::atomic_int _nestedDispatchCount{0};
    };

    std::atomic<NestedDispatchBarrier*> nestedDispatchBarrier{nullptr};

    class HostedNestedDispatchAlgorithm final : public GDALAlgorithm
    {
    public:
        explicit HostedNestedDispatchAlgorithm(
            NestedDispatchBarrier* const barrier)
            : GDALAlgorithm(
                  "mwg-test-activex-nested-progress",
                  "Test nested COM progress dispatch",
                  ""),
              _barrier(barrier)
        {
        }

    protected:
        bool RunImpl(GDALProgressFunc progress, void* userData) override
        {
            if (_barrier == nullptr || progress == nullptr)
            {
                return false;
            }

            struct FinishSignal final
            {
                NestedDispatchBarrier& barrier;
                ~FinishSignal()
                {
                    static_cast<void>(barrier.SignalWorkerFinished());
                }
            } finishSignal{*_barrier};

            if (progress(0.1, "COM nested progress", userData) == 0 ||
                !_barrier->WaitForSinkEntered())
            {
                return false;
            }
            if (progress(0.2, "COM nested progress", userData) == 0)
            {
                return false;
            }
            static_cast<void>(_barrier->SignalWakePosted());
            return _barrier->WaitForCompletionDelivery();
        }

    private:
        NestedDispatchBarrier* _barrier = nullptr;
    };

    class VectorPreparationBarrier final
    {
    public:
        ~VectorPreparationBarrier()
        {
            if (_started.Wait(0))
            {
                static_cast<void>(_release.Signal());
                static_cast<void>(_finished.Wait(10000));
            }
        }

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _started.IsValid() && _release.IsValid() && _finished.IsValid();
        }

        [[nodiscard]] bool WaitForStart(const DWORD timeout) const noexcept
        {
            return _started.Wait(timeout);
        }

        [[nodiscard]] bool Release() const noexcept { return _release.Signal(); }

        [[nodiscard]] bool WaitForFinish(const DWORD timeout) const noexcept
        {
            return _finished.Wait(timeout);
        }

        [[nodiscard]] DWORD ReleaseWaitResult() const noexcept
        {
            return _releaseWaitResult.load(std::memory_order_acquire);
        }

        static void Notify(void* const context, const bool finished) noexcept
        {
            auto& barrier = *static_cast<VectorPreparationBarrier*>(context);
            if (finished)
            {
                static_cast<void>(barrier._finished.Signal());
                return;
            }

            static_cast<void>(barrier._started.Signal());
            barrier._releaseWaitResult.store(
                WaitForSingleObject(barrier._release.Get(), 10000),
                std::memory_order_release);
        }

    private:
        ScopedEvent _started;
        ScopedEvent _release;
        ScopedEvent _finished;
        std::atomic<DWORD> _releaseWaitResult{WAIT_FAILED};
    };

    class ScopedVectorPreparationHook final
    {
    public:
        explicit ScopedVectorPreparationHook(
            const VectorPreparationHookSetter setter) noexcept
            : _setter(setter)
        {
        }

        ~ScopedVectorPreparationHook()
        {
            _setter(nullptr, nullptr);
        }

    private:
        VectorPreparationHookSetter _setter;
    };

    class ScopedResultMarshallingFailure final
    {
    public:
        explicit ScopedResultMarshallingFailure(const HMODULE module) noexcept
            : _setter(reinterpret_cast<ResultMarshallingFailureSetter>(
                  GetTestHookAddress(
                      module,
                      "MapWinGISControlSetResultMarshallingFailureForTesting")))
        {
            Reset();
        }

        ~ScopedResultMarshallingFailure()
        {
            Reset();
        }

        [[nodiscard]] bool IsAvailable() const noexcept
        {
            return _setter != nullptr;
        }

        void FailOnCall(const UINT call, const HRESULT failure) const noexcept
        {
            if (_setter != nullptr)
            {
                _setter(call, failure);
            }
        }

        void Reset() const noexcept
        {
            FailOnCall(0, S_OK);
        }

    private:
        ResultMarshallingFailureSetter _setter;
    };

    class GdalEventSubscription final
    {
    public:
        explicit GdalEventSubscription(IUnknown* control)
        {
            ATL::CComQIPtr<IConnectionPointContainer> connectionPoints(control);
            if (connectionPoints == nullptr)
            {
                _result = E_NOINTERFACE;
                return;
            }
            _result = connectionPoints->FindConnectionPoint(
                __uuidof(IMapWinGISControlEvents),
                &_connectionPoint);
            if (FAILED(_result))
            {
                return;
            }

            _sink.Attach(new GdalEventSink());
            _result = _connectionPoint->Advise(_sink.Get(), &_cookie);
        }

        ~GdalEventSubscription()
        {
            if (_connectionPoint != nullptr && _cookie != 0)
            {
                _connectionPoint->Unadvise(_cookie);
            }
        }

        GdalEventSubscription(const GdalEventSubscription&) = delete;
        GdalEventSubscription& operator=(const GdalEventSubscription&) = delete;

        [[nodiscard]] HRESULT Result() const noexcept { return _result; }
        [[nodiscard]] GdalEventSink* Sink() const noexcept { return _sink.Get(); }

    private:
        ATL::CComPtr<IConnectionPoint> _connectionPoint;
        ComPtr<GdalEventSink> _sink;
        DWORD _cookie = 0;
        HRESULT _result = E_FAIL;
    };

    class HostedProgressAlgorithm final : public GDALAlgorithm
    {
    public:
        HostedProgressAlgorithm()
            : GDALAlgorithm(
                  "mwg-test-activex-progress",
                  "Test hosted COM progress",
                  "")
        {
        }

    protected:
        bool RunImpl(GDALProgressFunc progress, void* userData) override
        {
            for (int step = 0; step <= 100; ++step)
            {
                if (progress != nullptr &&
                    progress(
                        static_cast<double>(step) / 100.0,
                        "COM progress",
                        userData) == 0)
                {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return true;
        }
    };

    class HostedDiagnosticsAlgorithm final : public GDALAlgorithm
    {
    public:
        HostedDiagnosticsAlgorithm()
            : GDALAlgorithm(
                  "mwg-test-activex-diagnostics",
                  "Test hosted COM diagnostics",
                  "")
        {
            AddArg("fail", 0, "Fail after a warning", &_fail);
        }

    protected:
        bool RunImpl(GDALProgressFunc, void*) override
        {
            ReportError(CE_Warning, CPLE_AppDefined, "%s", "COM test warning");
            if (_fail)
            {
                ReportError(CE_Failure, CPLE_AppDefined, "%s", "COM test failure");
                return false;
            }
            return true;
        }

    private:
        bool _fail = false;
    };

    void RegisterHostedTestAlgorithms()
    {
        static std::once_flag registrationFlag;
        std::call_once(registrationFlag, []
        {
            auto& registry = GDALGlobalAlgorithmRegistry::GetSingleton();
            registry.DeclareAlgorithm(
                {"mwg-test-activex", "progress"},
                [] { return std::make_unique<HostedProgressAlgorithm>(); });
            registry.DeclareAlgorithm(
                {"mwg-test-activex", "nested-progress"},
                []
                {
                    return std::make_unique<HostedNestedDispatchAlgorithm>(
                        nestedDispatchBarrier.load(std::memory_order_acquire));
                });
            registry.DeclareAlgorithm(
                {"mwg-test-activex", "diagnostics"},
                [] { return std::make_unique<HostedDiagnosticsAlgorithm>(); });
        });
    }

    struct ComCancellation final
    {
        IMapWinGISControlGdal* control = nullptr;
        LONGLONG operationId = 0;
        HRESULT first = E_FAIL;
        HRESULT repeated = E_FAIL;

        static HRESULT Cancel(void* context, const LONGLONG operationId)
        {
            auto& cancellation = *static_cast<ComCancellation*>(context);
            if (operationId != cancellation.operationId ||
                cancellation.first != E_FAIL)
            {
                return S_OK;
            }
            cancellation.first =
                cancellation.control->CancelGdalOperation(operationId);
            cancellation.repeated =
                cancellation.control->CancelGdalOperation(operationId);
            return S_OK;
        }
    };

    HRESULT FailProgress(void*, LONGLONG)
    {
        return E_FAIL;
    }

    // Simulates a sink that shows UI from a progress event: the nested pump
    // consumes dispatch messages posted while the control is still delivering.
    HRESULT PumpNestedMessages(void* const context, LONGLONG)
    {
        auto& barrier = *static_cast<NestedDispatchBarrier*>(context);
        if (barrier.NestedDispatchCount() != 0)
        {
            return barrier.SignalAllowFinish() ? S_OK : E_FAIL;
        }
        if (!barrier.SignalSinkEntered())
        {
            return E_FAIL;
        }

        const auto dispatchWake = [&barrier]
        {
            MSG message{};
            if (!::PeekMessageW(
                    &message,
                    nullptr,
                    mwg::activex::kGdalDispatchMessage,
                    mwg::activex::kGdalDispatchMessage,
                    PM_REMOVE))
            {
                return false;
            }
            ::DispatchMessageW(&message);
            barrier.RecordNestedDispatch();
            return true;
        };

        if (!barrier.WaitForWakePosted() || !dispatchWake())
        {
            return E_FAIL;
        }
        while (dispatchWake())
        {
        }
        return barrier.NestedDispatchCount() == 1 ? S_OK : E_FAIL;
    }

    HRESULT FailCompletion(void*, LONGLONG)
    {
        return E_FAIL;
    }

    struct ComEndAttempt final
    {
        IMapWinGISControlGdal* control = nullptr;
        HRESULT result = E_FAIL;

        static HRESULT TryEnd(void* context, const LONGLONG operationId)
        {
            auto& attempt = *static_cast<ComEndAttempt*>(context);
            VARIANT_BOOL succeeded = VARIANT_FALSE;
            VARIANT_BOOL cancelled = VARIANT_FALSE;
            LONG errorCode = 0;
            LONG callbackErrorCode = 0;
            BSTR callbackError = nullptr;
            BSTR summary = nullptr;
            BSTR diagnostics = nullptr;
            SAFEARRAY* warnings = nullptr;
            attempt.result = attempt.control->EndGdalOperation(
                operationId,
                &succeeded,
                &cancelled,
                &errorCode,
                &callbackErrorCode,
                &callbackError,
                &summary,
                &diagnostics,
                &warnings);
            SysFreeString(callbackError);
            SysFreeString(summary);
            SysFreeString(diagnostics);
            if (warnings != nullptr)
            {
                SafeArrayDestroy(warnings);
            }
            return S_OK;
        }
    };

    struct ComGdalResult final
    {
        VARIANT_BOOL succeeded = VARIANT_FALSE;
        VARIANT_BOOL cancelled = VARIANT_FALSE;
        LONG errorCode = 0;
        LONG callbackErrorCode = 0;
        std::wstring callbackError;
        std::wstring summary;
        std::wstring diagnostics;
        std::vector<std::wstring> warnings;
    };

    [[nodiscard]] HRESULT StartGdalOperation(
        IMapWinGISControlGdal* control,
        const std::wstring_view algorithmPath,
        const std::vector<std::wstring>& arguments,
        LONGLONG* operationId)
    {
        using BstrPtr = std::unique_ptr<wchar_t, decltype(&SysFreeString)>;
        BstrPtr algorithm(SysAllocStringLen(
            algorithmPath.data(),
            static_cast<UINT>(algorithmPath.size())), &SysFreeString);
        if (algorithm == nullptr)
        {
            return E_OUTOFMEMORY;
        }

        using SafeArrayPtr =
            std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)>;
        SafeArrayPtr array(
            SafeArrayCreateVector(
                VT_BSTR,
                0,
                static_cast<ULONG>(arguments.size())),
            &SafeArrayDestroy);
        if (array == nullptr)
        {
            return E_OUTOFMEMORY;
        }
        for (std::size_t offset = 0; offset < arguments.size(); ++offset)
        {
            BstrPtr argument(
                SysAllocStringLen(
                    arguments[offset].data(),
                    static_cast<UINT>(arguments[offset].size())),
                &SysFreeString);
            if (argument == nullptr)
            {
                return E_OUTOFMEMORY;
            }
            LONG index = static_cast<LONG>(offset);
            const HRESULT result = SafeArrayPutElement(
                array.get(),
                &index,
                argument.get());
            if (FAILED(result))
            {
                return result;
            }
        }
        return control->BeginGdalOperation(
            algorithm.get(),
            array.get(),
            operationId);
    }

    [[nodiscard]] HRESULT EndGdalOperation(
        IMapWinGISControlGdal* control,
        const LONGLONG operationId,
        ComGdalResult& result)
    {
        using BstrPtr = std::unique_ptr<wchar_t, decltype(&SysFreeString)>;
        using SafeArrayPtr =
            std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)>;
        BSTR rawSummary = nullptr;
        BSTR rawDiagnostics = nullptr;
        BSTR rawCallbackError = nullptr;
        SAFEARRAY* rawWarnings = nullptr;
        const HRESULT status = control->EndGdalOperation(
            operationId,
            &result.succeeded,
            &result.cancelled,
            &result.errorCode,
            &result.callbackErrorCode,
            &rawCallbackError,
            &rawSummary,
            &rawDiagnostics,
            &rawWarnings);
        BstrPtr summary(rawSummary, &SysFreeString);
        BstrPtr diagnostics(rawDiagnostics, &SysFreeString);
        BstrPtr callbackError(rawCallbackError, &SysFreeString);
        SafeArrayPtr warnings(rawWarnings, &SafeArrayDestroy);
        if (FAILED(status))
        {
            return status;
        }

        if (summary != nullptr)
        {
            result.summary.assign(summary.get(), SysStringLen(summary.get()));
        }
        if (callbackError != nullptr)
        {
            result.callbackError.assign(
                callbackError.get(),
                SysStringLen(callbackError.get()));
        }
        if (diagnostics != nullptr)
        {
            result.diagnostics.assign(
                diagnostics.get(),
                SysStringLen(diagnostics.get()));
        }
        if (warnings != nullptr)
        {
            LONG lowerBound = 0;
            LONG upperBound = -1;
            HRESULT arrayResult = SafeArrayGetLBound(
                warnings.get(),
                1,
                &lowerBound);
            if (FAILED(arrayResult))
            {
                return arrayResult;
            }
            arrayResult = SafeArrayGetUBound(warnings.get(), 1, &upperBound);
            if (FAILED(arrayResult))
            {
                return arrayResult;
            }
            for (LONG index = lowerBound; index <= upperBound; ++index)
            {
                BstrPtr warning(nullptr, &SysFreeString);
                BSTR rawWarning = nullptr;
                arrayResult = SafeArrayGetElement(
                    warnings.get(),
                    &index,
                    &rawWarning);
                warning.reset(rawWarning);
                if (FAILED(arrayResult))
                {
                    return arrayResult;
                }
                result.warnings.emplace_back(
                    warning.get(),
                    SysStringLen(warning.get()));
            }
        }
        return S_OK;
    }

    [[nodiscard]] bool PumpUntilGdalCompletionCount(
        GdalEventSink& sink,
        const LONGLONG operationId,
        const std::size_t expectedCount,
        const std::chrono::steady_clock::time_point deadline)
    {
        while (sink.CompletionCount(operationId) < expectedCount &&
               std::chrono::steady_clock::now() < deadline)
        {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE)
            {
                if (message.message == WM_QUIT)
                {
                    PostQuitMessage(static_cast<int>(message.wParam));
                    return false;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            Sleep(1);
        }
        return sink.CompletionCount(operationId) >= expectedCount;
    }

    [[nodiscard]] bool PumpUntilGdalCompletion(
        GdalEventSink& sink,
        const LONGLONG operationId,
        const std::chrono::steady_clock::time_point deadline)
    {
        return PumpUntilGdalCompletionCount(sink, operationId, 1, deadline);
    }

    [[nodiscard]] bool PumpGdalMessagesUntilIdle(
        const std::chrono::milliseconds quietPeriod,
        const std::chrono::steady_clock::time_point deadline)
    {
        auto idleSince = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() < deadline)
        {
            bool dispatchedMessage = false;
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE)
            {
                if (message.message == WM_QUIT)
                {
                    PostQuitMessage(static_cast<int>(message.wParam));
                    return false;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
                dispatchedMessage = true;
            }
            if (dispatchedMessage)
            {
                idleSince = std::chrono::steady_clock::now();
            }
            else if (std::chrono::steady_clock::now() - idleSince >= quietPeriod)
            {
                return true;
            }
            Sleep(1);
        }
        return false;
    }

    [[nodiscard]] bool WaitForGdalDispatchMessage(
        const std::chrono::steady_clock::time_point deadline)
    {
        MSG message{};
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (PeekMessageW(
                    &message,
                    nullptr,
                    mwg::activex::kGdalDispatchMessage,
                    mwg::activex::kGdalDispatchMessage,
                    PM_NOREMOVE) != FALSE)
            {
                return true;
            }
            Sleep(1);
        }
        return PeekMessageW(
            &message,
            nullptr,
            mwg::activex::kGdalDispatchMessage,
            mwg::activex::kGdalDispatchMessage,
            PM_NOREMOVE) != FALSE;
    }

    class CMapWinGISTestModule final :
        public ATL::CAtlExeModuleT<CMapWinGISTestModule>
    {
    };

    CMapWinGISTestModule gAtlTestModule;

    class BitmapSurface final
    {
    public:
        BitmapSurface(int width, int height) noexcept
        {
            _screen = GetDC(nullptr);
            if (_screen == nullptr)
            {
                return;
            }

            _memory = CreateCompatibleDC(_screen);
            if (_memory == nullptr)
            {
                return;
            }

            _bitmap = CreateCompatibleBitmap(_screen, width, height);
            if (_bitmap == nullptr)
            {
                return;
            }

            _previous = SelectObject(_memory, _bitmap);
        }

        ~BitmapSurface()
        {
            if (_previous != nullptr && _previous != HGDI_ERROR)
            {
                SelectObject(_memory, _previous);
            }
            if (_bitmap != nullptr)
            {
                DeleteObject(_bitmap);
            }
            if (_memory != nullptr)
            {
                DeleteDC(_memory);
            }
            if (_screen != nullptr)
            {
                ReleaseDC(nullptr, _screen);
            }
        }

        BitmapSurface(const BitmapSurface&) = delete;
        BitmapSurface& operator=(const BitmapSurface&) = delete;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return _memory != nullptr &&
                _bitmap != nullptr &&
                _previous != nullptr &&
                _previous != HGDI_ERROR;
        }

        [[nodiscard]] HDC Get() const noexcept
        {
            return _memory;
        }

    private:
        HDC _screen{};
        HDC _memory{};
        HBITMAP _bitmap{};
        HGDIOBJ _previous{};
    };

    [[nodiscard]] bool HasDifferentPixel(
        const HDC first,
        const HDC second,
        const int width,
        const int height) noexcept
    {
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                if (GetPixel(first, x, y) != GetPixel(second, x, y))
                {
                    return true;
                }
            }
        }
        return false;
    }

    void ExpectLayerFillNear(
        const HDC deviceContext,
        const int x,
        const int y,
        IUnknown* const automation,
        const int layerPosition = -1)
    {
        ComPtr<IMapWinGISControl4> control;
        ASSERT_EQ(automation->QueryInterface(
            IID_PPV_ARGS(&control)), S_OK);
        ComPtr<IMapWinGISControlLayerStyle> style;
        ASSERT_EQ(automation->QueryInterface(IID_PPV_ARGS(&style)), S_OK);
        LONG layerCount = 0;
        ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
        const int first = layerPosition < 0 ? 0 : layerPosition;
        const int end = layerPosition < 0 ? layerCount : layerPosition + 1;
        COLORREF expected = GetSysColor(COLOR_WINDOW);
        for (int position = first; position < end; ++position)
        {
            LONGLONG layerId = 0;
            ASSERT_EQ(control->GetLayerId(position, &layerId), S_OK);
            OLE_COLOR fillColor{};
            LONG fillTransparency = 0;
            VARIANT_BOOL fillVisible = VARIANT_FALSE;
            OLE_COLOR outlineColor{};
            LONG outlineTransparency = 0;
            LONG outlineWidth = 0;
            VARIANT_BOOL outlineVisible = VARIANT_FALSE;
            LONG lineWidth = 0;
            VARIANT_BOOL lineVisible = VARIANT_FALSE;
            LONG pointDiameter = 0;
            LONG pointOutlineWidth = 0;
            VARIANT_BOOL pointVisible = VARIANT_FALSE;
            ASSERT_EQ(style->GetLayerDrawingOptions(
                          layerId,
                          &fillColor,
                          &fillTransparency,
                          &fillVisible,
                          &outlineColor,
                          &outlineTransparency,
                          &outlineWidth,
                          &outlineVisible,
                          &lineWidth,
                          &lineVisible,
                          &pointDiameter,
                          &pointOutlineWidth,
                          &pointVisible),
                      S_OK);
            if (fillVisible != VARIANT_TRUE)
            {
                continue;
            }
            const int opacity = 255 - fillTransparency;
            expected = RGB(
                static_cast<unsigned int>(GetRValue(fillColor)) *
                        static_cast<unsigned int>(opacity) / 255U +
                    static_cast<unsigned int>(GetRValue(expected)) *
                        static_cast<unsigned int>(255 - opacity) / 255U,
                static_cast<unsigned int>(GetGValue(fillColor)) *
                        static_cast<unsigned int>(opacity) / 255U +
                    static_cast<unsigned int>(GetGValue(expected)) *
                        static_cast<unsigned int>(255 - opacity) / 255U,
                static_cast<unsigned int>(GetBValue(fillColor)) *
                        static_cast<unsigned int>(opacity) / 255U +
                    static_cast<unsigned int>(GetBValue(expected)) *
                        static_cast<unsigned int>(255 - opacity) / 255U);
        }
        const COLORREF actual = GetPixel(deviceContext, x, y);
        EXPECT_NEAR(GetRValue(actual), GetRValue(expected), 2);
        EXPECT_NEAR(GetGValue(actual), GetGValue(expected), 2);
        EXPECT_NEAR(GetBValue(actual), GetBValue(expected), 2);
    }

    class TestHostWindow final
    {
    public:
        TestHostWindow() noexcept
            : _handle(CreateWindowExW(
                  0,
                  L"STATIC",
                  L"MapWinGIS ActiveX host test",
                  WS_OVERLAPPEDWINDOW,
                  CW_USEDEFAULT,
                  CW_USEDEFAULT,
                  240,
                  180,
                  nullptr,
                  nullptr,
                  GetModuleHandleW(nullptr),
                  nullptr))
        {
        }

        ~TestHostWindow()
        {
            if (_handle != nullptr)
            {
                DestroyWindow(_handle);
            }
        }

        TestHostWindow(const TestHostWindow&) = delete;
        TestHostWindow& operator=(const TestHostWindow&) = delete;

        [[nodiscard]] HWND Get() const noexcept
        {
            return _handle;
        }

        [[nodiscard]] bool Destroy() noexcept
        {
            if (_handle == nullptr)
            {
                return true;
            }

            const BOOL result = DestroyWindow(_handle);
            if (result != FALSE)
            {
                _handle = nullptr;
            }
            return result != FALSE;
        }

    private:
        HWND _handle{};
    };

    class ComApartment final
    {
    public:
        ComApartment()
            : _result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))
        {
        }

        ~ComApartment()
        {
            if (SUCCEEDED(_result))
            {
                CoUninitialize();
            }
        }

        [[nodiscard]] HRESULT Result() const noexcept
        {
            return _result;
        }

    private:
        HRESULT _result;
    };

    struct ReleaseControlFromEvent final
    {
        TestHostWindow* window = nullptr;
        ATL::CComPtrBase<IMapWinGISControlGdal>* control = nullptr;

        static HRESULT Release(void* context, LONGLONG)
        {
            auto& release = *static_cast<ReleaseControlFromEvent*>(context);
            (void)release.window->Destroy();
            release.control->Release();
            return S_OK;
        }
    };

    class Module final
    {
    public:
        explicit Module(HMODULE handle) noexcept
            : _handle(handle)
        {
        }

        ~Module()
        {
            if (_handle != nullptr)
            {
                FreeLibrary(_handle);
            }
        }

        Module(const Module&) = delete;
        Module& operator=(const Module&) = delete;

        [[nodiscard]] HMODULE Get() const noexcept
        {
            return _handle;
        }

    private:
        HMODULE _handle;
    };

    class ActiveXMapTest : public testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_TRUE(SUCCEEDED(_apartment.Result()));
            wchar_t executablePath[MAX_PATH]{};
            const DWORD length = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
            ASSERT_GT(length, 0U);
            ASSERT_LT(length, static_cast<DWORD>(MAX_PATH));
            _module = std::make_unique<Module>(LoadLibraryW(
                (std::filesystem::path(executablePath).parent_path() / L"MapWinGIS.ocx").c_str()));
            ASSERT_NE(_module->Get(), nullptr);
            using GetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
            const auto getClassObject = reinterpret_cast<GetClassObject>(
                GetProcAddress(_module->Get(), "DllGetClassObject"));
            ASSERT_NE(getClassObject, nullptr);
            ComPtr<IClassFactory> factory;
            ASSERT_EQ(getClassObject(__uuidof(MapWinGISControl), IID_PPV_ARGS(&factory)), S_OK);
            ASSERT_EQ(factory->CreateInstance(nullptr, IID_PPV_ARGS(&_control)), S_OK);
            ASSERT_EQ(_control.As(&_window), S_OK);
            ASSERT_EQ(_control.As(&_viewObject), S_OK);
            ASSERT_EQ(_control->put_RenderingBackendPreference(ATL::CComBSTR(L"GDI")), S_OK);
            ComPtr<IMapWinGISControlTiles> tiles;
            ASSERT_EQ(_control.As(&tiles), S_OK);
            const std::filesystem::path cachePath =
                _directory.Path() / "control-tiles.sqlite";
            ASSERT_EQ(
                tiles->put_TileDiskCachePath(
                    ATL::CComBSTR(cachePath.c_str())),
                S_OK);
        }

        HRESULT LoadRectangles(const std::vector<mwg::Extent>& rectangles)
        {
            const auto path = mwg::test::MakeRectanglesDataset(
                _directory.Path(), "layer-" + std::to_string(_datasetCount++) + ".gpkg", rectangles);
            return _control->LoadVectorDataset(ATL::CComBSTR(path.c_str()));
        }

        void LoadRectanglesWithFillMeshes(const std::vector<mwg::Extent>& rectangles)
        {
            const auto path = mwg::test::MakeRectanglesDataset(
                _directory.Path(), "layer-" + std::to_string(_datasetCount++) + ".gpkg", rectangles);
            auto dataset = mwg::VectorDataset::Open(path);
            mwg::activex::testing::MapWinGISControlTestAccess::AddLayerWithFillMeshes(
                mwg::activex::testing::MapWinGISControlTestAccess::Control(_control.Get()),
                std::move(dataset));
        }

        HRESULT LoadLine()
        {
            const auto path = _directory.Path() / "line.geojson";
            std::ofstream output(path);
            output << R"({"type":"FeatureCollection","features":[{"type":"Feature","properties":{},"geometry":{"type":"LineString","coordinates":[[1000,1000],[1010,1010]]}}]})";
            output.close();
            if (!output)
            {
                return E_FAIL;
            }
            return _control->LoadVectorDataset(ATL::CComBSTR(path.c_str()));
        }

        HRESULT LoadPoint()
        {
            const auto path = _directory.Path() / "point.geojson";
            std::ofstream output(path);
            output << R"({"type":"FeatureCollection","features":[{"type":"Feature","properties":{},"geometry":{"type":"Point","coordinates":[1005,1005]}}]})";
            output.close();
            if (!output)
            {
                return E_FAIL;
            }
            return _control->LoadVectorDataset(ATL::CComBSTR(path.c_str()));
        }

        HRESULT LoadMultiPoint()
        {
            const auto path = _directory.Path() / "multipoint.geojson";
            std::ofstream output(path);
            output << R"({"type":"FeatureCollection","features":[{"type":"Feature","properties":{},"geometry":{"type":"MultiPoint","coordinates":[[1002,1002],[1005,1005],[1008,1008]]}}]})";
            output.close();
            if (!output)
            {
                return E_FAIL;
            }
            return _control->LoadVectorDataset(ATL::CComBSTR(path.c_str()));
        }

        HRESULT Resize(const int width, const int height)
        {
            LRESULT result = 0;
            return _window->OnWindowMessage(WM_SIZE, 0, MAKELPARAM(width, height), &result);
        }

        HRESULT Draw(const HDC target, const int width, const int height)
        {
            const RECTL bounds{0, 0, width, height};
            return _viewObject->Draw(
                DVASPECT_CONTENT, -1, nullptr, nullptr, nullptr, target,
                &bounds, nullptr, nullptr, 0);
        }

        ComApartment _apartment;
        std::unique_ptr<Module> _module;
        mwg::test::TempDirectory _directory;
        std::unique_ptr<mwg::test::VectorReadTestDriver> _readDriver;
        ComPtr<IMapWinGISControl3> _control;
        ComPtr<IOleInPlaceObjectWindowless> _window;
        ComPtr<IViewObjectEx> _viewObject;
        int _datasetCount = 0;
    };

}

TEST(InteractionCursors, ReturnsUsableCursorHandles)
{
    const std::array cursors{
        mwg::activex::InteractionCursors::Pan(),
        mwg::activex::InteractionCursors::PanDragging(),
        mwg::activex::InteractionCursors::ZoomIn(),
        mwg::activex::InteractionCursors::ZoomOut()};

    for (const HCURSOR cursor : cursors)
    {
        ASSERT_NE(cursor, nullptr);
        ICONINFO info{};
        const BOOL gotInfo = ::GetIconInfo(cursor, &info);
        EXPECT_NE(gotInfo, FALSE);
        if (gotInfo != FALSE)
        {
            EXPECT_FALSE(info.fIcon);
            EXPECT_NE(info.hbmMask, nullptr);
            if (info.hbmMask != nullptr)
            {
                static_cast<void>(::DeleteObject(info.hbmMask));
            }
            if (info.hbmColor != nullptr)
            {
                static_cast<void>(::DeleteObject(info.hbmColor));
            }
        }
    }
}

TEST_F(ActiveXMapTest, InvalidArgumentsSetComErrorInfoForEachAutomationInterface)
{
    const auto expectDescription = [](const wchar_t* expected)
    {
        ComPtr<IErrorInfo> errorInfo;
        EXPECT_EQ(::GetErrorInfo(0, &errorInfo), S_OK);
        if (errorInfo == nullptr) return;
        BSTR description = nullptr;
        EXPECT_EQ(errorInfo->GetDescription(&description), S_OK);
        std::unique_ptr<wchar_t, decltype(&::SysFreeString)> text{description, &::SysFreeString};
        ASSERT_NE(text, nullptr);
        EXPECT_NE(std::wstring(text.get()).find(expected), std::wstring::npos);
    };

    ComPtr<IMapWinGISControlGdal> gdal;
    ASSERT_EQ(_control.As(&gdal), S_OK);
    BSTR emptyAlgorithm = ::SysAllocStringLen(nullptr, 0);
    ASSERT_NE(emptyAlgorithm, nullptr);
    LONGLONG operationId = 0;
    EXPECT_EQ(gdal->BeginGdalOperation(emptyAlgorithm, nullptr, &operationId), E_INVALIDARG);
    ::SysFreeString(emptyAlgorithm);
    expectDescription(L"algorithm path");

    ComPtr<IMapWinGISControl> legacy;
    ASSERT_EQ(_control.As(&legacy), S_OK);
    EXPECT_EQ(legacy->LoadVectorDataset(nullptr), E_INVALIDARG);
    expectDescription(L"dataset path");

    ComPtr<IMapWinGISControl4> current;
    ASSERT_EQ(_control.As(&current), S_OK);
    EXPECT_EQ(current->ZoomToLayer(0), E_INVALIDARG);
    expectDescription(L"Layer ID");

    // Rendering properties are declared on IMapWinGISControl2, so their error
    // information must name that interface for clients that only know it.
    ComPtr<IMapWinGISControl2> rendering;
    ASSERT_EQ(_control.As(&rendering), S_OK);
    EXPECT_EQ(rendering->put_RenderingBackendPreference(ATL::CComBSTR(L"Vulkan")), E_INVALIDARG);
    ComPtr<IErrorInfo> renderingError;
    ASSERT_EQ(::GetErrorInfo(0, &renderingError), S_OK);
    ASSERT_NE(renderingError, nullptr);
    GUID source{};
    ASSERT_EQ(renderingError->GetGUID(&source), S_OK);
    EXPECT_TRUE(IsEqualGUID(source, __uuidof(IMapWinGISControl2)));
}

TEST_F(ActiveXMapTest, LoadsStackAndClearReleasesTheDatasets)
{
    ASSERT_EQ(LoadRectangles({{0, 0, 2, 2}, {3, 0, 5, 2}}), S_OK);
    ASSERT_EQ(LoadRectangles({{10, 0, 12, 2}}), S_OK);
    LONGLONG count = -1;
    for (int read = 0; read < 3; ++read)
    {
        ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
        EXPECT_EQ(count, 3);
    }
    EXPECT_EQ(_control->get_FeatureCount(nullptr), E_POINTER);
    ASSERT_EQ(_control->ClearLayers(), S_OK);
    ASSERT_EQ(_control->ClearLayers(), S_OK);
    VARIANT_BOOL loaded = VARIANT_TRUE;
    ASSERT_EQ(_control->get_LayerLoaded(&loaded), S_OK);
    EXPECT_EQ(loaded, VARIANT_FALSE);
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 0);
    // Windows refuses an exclusive file open while GDAL still holds it.
    const auto path = _directory.Path() / "layer-0.gpkg";
    const HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(file, INVALID_HANDLE_VALUE);
    CloseHandle(file);
    ASSERT_EQ(LoadRectangles({{0, 0, 2, 2}}), S_OK);
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 1);
}

TEST_F(ActiveXMapTest, EndLoadVectorDatasetDispatchesCompletionWithoutPumpingMessages)
{
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);
    VectorLoadCompletionObservation observation{control.Get()};
    subscription.Sink()->SetCompletionCallback(
        &VectorLoadCompletionObservation::Observe,
        &observation);

    const std::vector<mwg::Extent> rectangles{{0, 0, 2, 2}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-end-before-dispatch.gpkg",
        rectangles);
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_GT(operationId, 0);

    ASSERT_TRUE(WaitForGdalDispatchMessage(
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 0u);

    VARIANT_BOOL succeeded = VARIANT_TRUE;
    VARIANT_BOOL cancelled = VARIANT_TRUE;
    LONGLONG layerId = -1;
    BSTR summary = nullptr;
    BSTR diagnostics = nullptr;
    HRESULT endResult = E_PENDING;
    const auto endDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (endResult == E_PENDING &&
           std::chrono::steady_clock::now() < endDeadline)
    {
        endResult = control->EndLoadVectorDataset(
            operationId,
            &succeeded,
            &cancelled,
            &layerId,
            &summary,
            &diagnostics);
        if (endResult == E_PENDING)
        {
            Sleep(1);
        }
    }
    ASSERT_EQ(endResult, S_OK);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> summaryText(
        summary,
        &SysFreeString);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> diagnosticText(
        diagnostics,
        &SysFreeString);
    EXPECT_EQ(succeeded, VARIANT_TRUE);
    EXPECT_EQ(cancelled, VARIANT_FALSE);
    EXPECT_GT(layerId, 0);
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 1u);
    EXPECT_EQ(observation.layerCountResult, S_OK);
    EXPECT_EQ(observation.featureCountResult, S_OK);
    EXPECT_EQ(observation.layerCount, 1);
    EXPECT_EQ(observation.featureCount, 1);
    ASSERT_TRUE(PumpGdalMessagesUntilIdle(
        std::chrono::milliseconds(25),
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 1u);
}

TEST_F(ActiveXMapTest, EndLoadVectorDatasetCanRetryAfterMarshallingFailure)
{
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);
    ScopedResultMarshallingFailure failure(_module->Get());
    if (!failure.IsAvailable())
    {
        GTEST_SKIP() << "MapWinGIS.ocx was built without MWG_ENABLE_ACTIVEX_TEST_HOOKS.";
    }

    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-marshalling-retry.gpkg",
        std::vector<mwg::Extent>{{0, 0, 2, 2}});
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_TRUE(PumpUntilGdalCompletion(
        *subscription.Sink(),
        operationId,
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));

    failure.FailOnCall(2, E_FAIL);
    VARIANT_BOOL succeeded = VARIANT_TRUE;
    VARIANT_BOOL cancelled = VARIANT_TRUE;
    LONGLONG layerId = -1;
    BSTR summary = nullptr;
    BSTR diagnostics = nullptr;
    EXPECT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &summary,
        &diagnostics), E_FAIL);
    EXPECT_EQ(succeeded, VARIANT_FALSE);
    EXPECT_EQ(cancelled, VARIANT_FALSE);
    EXPECT_EQ(layerId, 0);
    EXPECT_EQ(summary, nullptr);
    EXPECT_EQ(diagnostics, nullptr);

    failure.Reset();
    ASSERT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &summary,
        &diagnostics), S_OK);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> summaryText(
        summary,
        &SysFreeString);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> diagnosticText(
        diagnostics,
        &SysFreeString);
    EXPECT_EQ(succeeded, VARIANT_TRUE);
    EXPECT_EQ(cancelled, VARIANT_FALSE);
    EXPECT_GT(layerId, 0);
    ASSERT_NE(summaryText, nullptr);
    EXPECT_NE(
        std::wstring(summaryText.get()).find(L"loaded"),
        std::wstring::npos);
    LONG layerCount = 0;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 1);
}

TEST_F(ActiveXMapTest, EndGdalOperationCanRetryAfterMarshallingFailure)
{
    RegisterHostedTestAlgorithms();
    ComPtr<IMapWinGISControlGdal> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);
    ScopedResultMarshallingFailure failure(_module->Get());
    if (!failure.IsAvailable())
    {
        GTEST_SKIP() << "MapWinGIS.ocx was built without MWG_ENABLE_ACTIVEX_TEST_HOOKS.";
    }

    LONGLONG operationId = 0;
    ASSERT_EQ(StartGdalOperation(
        control.Get(),
        L"mwg-test-activex diagnostics",
        {},
        &operationId), S_OK);
    ASSERT_TRUE(PumpUntilGdalCompletion(
        *subscription.Sink(),
        operationId,
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));

    failure.FailOnCall(2, E_OUTOFMEMORY);
    ComGdalResult failedResult;
    EXPECT_EQ(EndGdalOperation(control.Get(), operationId, failedResult), E_OUTOFMEMORY);

    failure.Reset();
    ComGdalResult result;
    ASSERT_EQ(EndGdalOperation(control.Get(), operationId, result), S_OK);
    EXPECT_EQ(result.succeeded, VARIANT_TRUE);
    EXPECT_EQ(result.cancelled, VARIANT_FALSE);
    EXPECT_EQ(result.warnings.size(), 1u);
    EXPECT_NE(
        result.warnings.front().find(L"COM test warning"),
        std::wstring::npos);
}

TEST_F(ActiveXMapTest, EndGdalOperationDispatchesCompletionWithoutPumpingMessages)
{
    RegisterHostedTestAlgorithms();
    ComPtr<IMapWinGISControlGdal> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);

    LONGLONG operationId = 0;
    ASSERT_EQ(StartGdalOperation(
        control.Get(),
        L"mwg-test-activex diagnostics",
        {},
        &operationId), S_OK);
    ASSERT_TRUE(WaitForGdalDispatchMessage(
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 0u);

    ComGdalResult result;
    HRESULT endResult = E_PENDING;
    const auto endDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (endResult == E_PENDING &&
           std::chrono::steady_clock::now() < endDeadline)
    {
        endResult = EndGdalOperation(control.Get(), operationId, result);
        if (endResult == E_PENDING)
        {
            Sleep(1);
        }
    }
    ASSERT_EQ(endResult, S_OK);
    EXPECT_EQ(result.succeeded, VARIANT_TRUE);
    EXPECT_EQ(result.cancelled, VARIANT_FALSE);
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 1u);

    ASSERT_TRUE(PumpGdalMessagesUntilIdle(
        std::chrono::milliseconds(25),
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 1u);
}

TEST_F(ActiveXMapTest, LoadsVectorDatasetAsynchronouslyAndCommitsBeforeCompletionEvent)
{
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);
    VectorLoadCompletionObservation observation{control.Get()};
    subscription.Sink()->SetCompletionCallback(
        &VectorLoadCompletionObservation::Observe,
        &observation);

    const std::vector<mwg::Extent> rectangles{{0, 0, 2, 2}, {3, 0, 5, 2}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-load.gpkg",
        rectangles);
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_GT(operationId, 0);

    LONG layerCount = -1;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 0);
    ASSERT_TRUE(PumpUntilGdalCompletion(
        *subscription.Sink(),
        operationId,
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_TRUE(subscription.Sink()->WasDeliveredOn(std::this_thread::get_id()));
    EXPECT_EQ(observation.layerCountResult, S_OK);
    EXPECT_EQ(observation.featureCountResult, S_OK);
    EXPECT_EQ(observation.layerCount, 1);
    EXPECT_EQ(observation.featureCount, 2);

    ComPtr<IOleInPlaceObjectWindowless> window;
    ASSERT_EQ(control.As(&window), S_OK);
    LRESULT windowMessageResult = 0;
    ASSERT_TRUE(SUCCEEDED(window->OnWindowMessage(
        WM_DESTROY,
        0,
        0,
        &windowMessageResult)));
    ASSERT_TRUE(SUCCEEDED(window->OnWindowMessage(
        WM_CREATE,
        0,
        0,
        &windowMessageResult)));
    ASSERT_TRUE(PumpGdalMessagesUntilIdle(
        std::chrono::milliseconds(25),
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(subscription.Sink()->CompletionCount(operationId), 1u);
    EXPECT_EQ(observation.layerCountResult, S_OK);
    EXPECT_EQ(observation.featureCountResult, S_OK);
    EXPECT_EQ(observation.layerCount, 1);
    EXPECT_EQ(observation.featureCount, 2);

    VARIANT_BOOL succeeded = VARIANT_FALSE;
    VARIANT_BOOL cancelled = VARIANT_TRUE;
    LONGLONG layerId = 0;
    BSTR rawSummary = nullptr;
    BSTR rawDiagnostics = nullptr;
    ASSERT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &rawSummary,
        &rawDiagnostics), S_OK);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> summary(
        rawSummary,
        &SysFreeString);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> diagnostics(
        rawDiagnostics,
        &SysFreeString);
    EXPECT_EQ(succeeded, VARIANT_TRUE);
    EXPECT_EQ(cancelled, VARIANT_FALSE);
    EXPECT_GT(layerId, 0);
    ASSERT_NE(summary, nullptr);
    EXPECT_NE(std::wstring(summary.get()).find(L"loaded"), std::wstring::npos);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 1);
    LONGLONG featureCount = 0;
    ASSERT_EQ(_control->get_FeatureCount(&featureCount), S_OK);
    EXPECT_EQ(featureCount, 2);
}

TEST_F(ActiveXMapTest, MouseZoomCentersTheSelectedMapArea)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;

    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(Resize(320, 240), S_OK);
    ComPtr<IMapWinGISControl4> navigation;
    ASSERT_EQ(_control.As(&navigation), S_OK);
    ASSERT_EQ(navigation->FitToMap(), S_OK);

    CMapWinGISControl& nativeControl = Access::Control(_control.Get());
    const POINT selectionStart{100, 80};
    const POINT selectionEnd{148, 104};
    const mwg::Viewport initialViewport = Access::Viewport(nativeControl);
    const auto selectionTopLeft = initialViewport.ScreenToMap(
        {static_cast<double>(selectionStart.x),
         static_cast<double>(selectionStart.y)});
    const auto selectionBottomRight = initialViewport.ScreenToMap(
        {static_cast<double>(selectionEnd.x),
         static_cast<double>(selectionEnd.y)});
    ASSERT_TRUE(selectionTopLeft.has_value());
    ASSERT_TRUE(selectionBottomRight.has_value());
    const mwg::Extent selection{
        std::min(selectionTopLeft->x, selectionBottomRight->x),
        std::min(selectionTopLeft->y, selectionBottomRight->y),
        std::max(selectionTopLeft->x, selectionBottomRight->x),
        std::max(selectionTopLeft->y, selectionBottomRight->y)};

    Access::StageMouseZoom(nativeControl, selectionStart, selectionEnd);
    LRESULT inputResult = 0;
    ASSERT_EQ(
        _window->OnWindowMessage(
            WM_LBUTTONUP,
            0,
            MAKELPARAM(selectionEnd.x, selectionEnd.y),
            &inputResult),
        S_OK);
    EXPECT_FALSE(Access::IsMouseZooming(nativeControl));

    const mwg::Viewport zoomedViewport = Access::Viewport(nativeControl);
    const auto selectionCenter = zoomedViewport.MapToScreen(
        {selection.CenterX(), selection.CenterY()});
    ASSERT_TRUE(selectionCenter.has_value());
    EXPECT_NEAR(selectionCenter->x, 160.0, 1.0);
    EXPECT_NEAR(selectionCenter->y, 120.0, 1.0);

    const mwg::Extent visibleExtent = zoomedViewport.VisibleExtent();
    const auto zoomedResolution = zoomedViewport.Resolution();
    ASSERT_TRUE(zoomedResolution.has_value());
    const double containmentTolerance = *zoomedResolution * 1.0e-6;
    EXPECT_LE(visibleExtent.xMin - containmentTolerance, selection.xMin);
    EXPECT_GE(visibleExtent.xMax + containmentTolerance, selection.xMax);
    EXPECT_LE(visibleExtent.yMin - containmentTolerance, selection.yMin);
    EXPECT_GE(visibleExtent.yMax + containmentTolerance, selection.yMax);
}

TEST_F(ActiveXMapTest, MouseModePanDragMovesTheViewAndClearsItsLayerCache)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);

    CMapWinGISControl& native = Access::Control(_control.Get());
    TestHostWindow host;
    ASSERT_NE(host.Get(), nullptr);
    RECT controlBounds{0, 0, 320, 240};
    ASSERT_NE(native.CreateControlWindow(host.Get(), controlBounds), nullptr);
    ASSERT_EQ(Resize(320, 240), S_OK);

    BitmapSurface surface(320, 240);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 320, 240), S_OK);
    ASSERT_TRUE(Access::CacheValid(native));

    const mwg::Viewport initialViewport = Access::Viewport(native);
    const auto initialCenter = initialViewport.Center();
    const auto resolution = initialViewport.Resolution();
    ASSERT_TRUE(initialCenter.has_value());
    ASSERT_TRUE(resolution.has_value());

    constexpr POINT start{100, 80};
    constexpr POINT finish{140, 110};
    LRESULT result = 0;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_LBUTTONDOWN,
        MK_LBUTTON,
        MAKELPARAM(start.x, start.y),
        &result), S_OK);
    ASSERT_EQ(_window->OnWindowMessage(
        WM_MOUSEMOVE,
        MK_LBUTTON,
        MAKELPARAM(finish.x, finish.y),
        &result), S_OK);

    EXPECT_TRUE(Access::IsPanning(native));
    EXPECT_TRUE(Access::CacheValid(native));
    const auto draggingCenter = Access::Viewport(native).Center();
    ASSERT_TRUE(draggingCenter.has_value());
    EXPECT_NEAR(draggingCenter->x, initialCenter->x - 40.0 * *resolution, 1.0e-9);
    EXPECT_NEAR(draggingCenter->y, initialCenter->y + 30.0 * *resolution, 1.0e-9);

    ASSERT_EQ(_window->OnWindowMessage(
        WM_LBUTTONUP,
        0,
        MAKELPARAM(finish.x, finish.y),
        &result), S_OK);
    EXPECT_FALSE(Access::IsPanning(native));
    EXPECT_FALSE(Access::CacheValid(native));
}

TEST_F(ActiveXMapTest, MouseModeZoomInCentersOnClickAndZoomOutKeepsPointerAnchored)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(Resize(320, 240), S_OK);
    ComPtr<IMapWinGISControl6> modes;
    ASSERT_EQ(_control.As(&modes), S_OK);
    ASSERT_EQ(modes->FitToMap(), S_OK);
    ASSERT_EQ(modes->put_MouseMode(1), S_OK);
    CMapWinGISControl& native = Access::Control(_control.Get());
    const POINT point{100, 80};
    const auto before = Access::Viewport(native);
    const auto anchor = before.ScreenToMap({100.0, 80.0});
    ASSERT_TRUE(anchor.has_value());
    Access::StageMousePress(native, point);
    LRESULT result = 0;
    ASSERT_EQ(_window->OnWindowMessage(WM_LBUTTONUP, 0, MAKELPARAM(point.x, point.y), &result), S_OK);
    const auto after = Access::Viewport(native);
    EXPECT_LT(after.Resolution().value(), before.Resolution().value());
    const auto center = after.Center();
    ASSERT_TRUE(center.has_value());
    EXPECT_NEAR(center->x, anchor->x, 1e-6);
    EXPECT_NEAR(center->y, anchor->y, 1e-6);

    const auto beforeZoomOut = Access::Viewport(native);
    const auto zoomOutAnchor = beforeZoomOut.ScreenToMap({100.0, 80.0});
    ASSERT_TRUE(zoomOutAnchor.has_value());
    Access::StageMousePress(native, point, true);
    ASSERT_EQ(_window->OnWindowMessage(WM_LBUTTONUP, 0, MAKELPARAM(point.x, point.y), &result), S_OK);
    const auto afterZoomOut = Access::Viewport(native);
    EXPECT_GT(afterZoomOut.Resolution().value(), after.Resolution().value());
    const auto zoomOutScreen = afterZoomOut.MapToScreen(*zoomOutAnchor);
    ASSERT_TRUE(zoomOutScreen.has_value());
    EXPECT_NEAR(zoomOutScreen->x, 100.0, 1e-6);
    EXPECT_NEAR(zoomOutScreen->y, 80.0, 1e-6);
}

TEST_F(ActiveXMapTest, MouseModeChangeCancelsAnInProgressRectangle)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(Resize(320, 240), S_OK);
    ComPtr<IMapWinGISControl6> modes;
    ASSERT_EQ(_control.As(&modes), S_OK);
    ASSERT_EQ(modes->FitToMap(), S_OK);
    ASSERT_EQ(modes->put_MouseMode(1), S_OK);
    CMapWinGISControl& native = Access::Control(_control.Get());
    const double resolution = Access::Resolution(native);
    Access::StageMousePress(native, POINT{100, 80});
    LRESULT result = 0;
    ASSERT_EQ(_window->OnWindowMessage(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(150, 110), &result), S_OK);
    EXPECT_TRUE(Access::IsMouseZooming(native));
    ASSERT_EQ(modes->put_MouseMode(2), S_OK);
    EXPECT_FALSE(Access::IsMouseZooming(native));
    (void)_window->OnWindowMessage(WM_LBUTTONUP, 0, MAKELPARAM(150, 110), &result);
    EXPECT_DOUBLE_EQ(Access::Resolution(native), resolution);
}

TEST_F(ActiveXMapTest, SpaceAcceleratorAndFocusLossRestoreSelectedMode)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    using mwg::activex::MouseMode;
    ComPtr<IMapWinGISControl6> modes;
    ASSERT_EQ(_control.As(&modes), S_OK);
    ComPtr<IOleInPlaceActiveObject> active;
    ASSERT_EQ(_control.As(&active), S_OK);
    CMapWinGISControl& native = Access::Control(_control.Get());
    MSG dialogKey{};
    dialogKey.message = WM_KEYDOWN;
    dialogKey.wParam = VK_SPACE;
    LRESULT result = 0;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_GETDLGCODE,
        0,
        reinterpret_cast<LPARAM>(&dialogKey),
        &result), S_OK);
    EXPECT_EQ(result, DLGC_WANTMESSAGE);
    dialogKey.wParam = VK_TAB;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_GETDLGCODE,
        0,
        reinterpret_cast<LPARAM>(&dialogKey),
        &result), S_OK);
    EXPECT_EQ(result, 0);
    dialogKey.message = WM_SYSKEYDOWN;
    dialogKey.wParam = VK_SPACE;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_GETDLGCODE,
        0,
        reinterpret_cast<LPARAM>(&dialogKey),
        &result), S_OK);
    EXPECT_EQ(result, DLGC_WANTMESSAGE);
    dialogKey.message = WM_KEYUP;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_GETDLGCODE,
        0,
        reinterpret_cast<LPARAM>(&dialogKey),
        &result), S_OK);
    EXPECT_EQ(result, DLGC_WANTMESSAGE);
    dialogKey.message = WM_MOUSEMOVE;
    ASSERT_EQ(_window->OnWindowMessage(
        WM_GETDLGCODE,
        0,
        reinterpret_cast<LPARAM>(&dialogKey),
        &result), S_OK);
    EXPECT_EQ(result, 0);
    ASSERT_EQ(_window->OnWindowMessage(WM_GETDLGCODE, VK_SPACE, 0, &result), S_OK);
    EXPECT_EQ(result, DLGC_WANTMESSAGE);

    ASSERT_EQ(modes->put_MouseMode(1), S_OK);
    MSG key{};
    key.message = WM_KEYDOWN;
    key.wParam = VK_SPACE;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_EQ(Access::EffectiveMouseMode(native), MouseMode::Pan);
    ASSERT_EQ(modes->put_MouseMode(2), S_OK);
    EXPECT_EQ(Access::EffectiveMouseMode(native), MouseMode::Pan);
    LONG selected = -1;
    ASSERT_EQ(modes->get_MouseMode(&selected), S_OK);
    EXPECT_EQ(selected, 2);
    key.message = WM_KEYUP;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_EQ(Access::EffectiveMouseMode(native), MouseMode::ZoomOut);
    key.message = WM_KEYDOWN;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    (void)_window->OnWindowMessage(WM_KILLFOCUS, 0, 0, &result);
    EXPECT_EQ(Access::EffectiveMouseMode(native), MouseMode::ZoomOut);
}

TEST_F(ActiveXMapTest, ClosingTheControlFromTheLoadCommitViewChangeIsSafe)
{
    class ClosingViewChangeSink final :
        public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IAdviseSink>
    {
    public:
        explicit ClosingViewChangeSink(IOleObject* object) noexcept : _object(object) {}
        void STDMETHODCALLTYPE OnDataChange(FORMATETC*, STGMEDIUM*) override {}
        void STDMETHODCALLTYPE OnViewChange(DWORD, LONG) override
        {
            if (closeResult == S_FALSE)
            {
                closeResult = _object->Close(OLECLOSE_NOSAVE);
            }
        }
        void STDMETHODCALLTYPE OnRename(IMoniker*) override {}
        void STDMETHODCALLTYPE OnSave() override {}
        void STDMETHODCALLTYPE OnClose() override {}
        HRESULT closeResult = S_FALSE;

    private:
        IOleObject* _object;
    };

    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    ComPtr<IOleObject> oleObject;
    ASSERT_EQ(_control.As(&oleObject), S_OK);
    const auto sink = Microsoft::WRL::Make<ClosingViewChangeSink>(oleObject.Get());
    ASSERT_NE(sink, nullptr);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, sink.Get()), S_OK);

    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-close-on-commit.gpkg",
        std::vector<mwg::Extent>{{0, 0, 2, 2}});
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);

    // The commit's FireViewChange re-enters Close, which discards every load
    // state; the commit must finish on its own reference to the state.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (sink->closeResult == S_FALSE && std::chrono::steady_clock::now() < deadline)
    {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE)
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(1);
    }
    ASSERT_EQ(sink->closeResult, S_OK);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, nullptr), S_OK);

    VARIANT_BOOL succeeded = VARIANT_TRUE;
    VARIANT_BOOL cancelled = VARIANT_TRUE;
    LONGLONG layerId = -1;
    BSTR summary = nullptr;
    BSTR diagnostics = nullptr;
    EXPECT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &summary,
        &diagnostics), E_INVALIDARG);
    EXPECT_EQ(summary, nullptr);
    EXPECT_EQ(diagnostics, nullptr);
    LONG layerCount = 0;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 1);
}

TEST_F(ActiveXMapTest, CancellingVectorDatasetLoadLeavesTheMapUnchanged)
{
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);

    const std::vector<mwg::Extent> rectangles{{0, 0, 2, 2}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-cancel.gpkg",
        rectangles);
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_GT(operationId, 0);
    ASSERT_TRUE(WaitForGdalDispatchMessage(
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    EXPECT_EQ(control->CancelLoadVectorDataset(operationId), S_OK);
    ASSERT_TRUE(PumpUntilGdalCompletion(
        *subscription.Sink(),
        operationId,
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));

    VARIANT_BOOL succeeded = VARIANT_TRUE;
    VARIANT_BOOL cancelled = VARIANT_FALSE;
    LONGLONG layerId = -1;
    BSTR summary = nullptr;
    BSTR diagnostics = nullptr;
    ASSERT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &summary,
        &diagnostics), S_OK);
    ::SysFreeString(summary);
    ::SysFreeString(diagnostics);
    EXPECT_EQ(succeeded, VARIANT_FALSE);
    EXPECT_EQ(cancelled, VARIANT_TRUE);
    EXPECT_EQ(layerId, 0);
    LONG layerCount = -1;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 0);
    LONGLONG featureCount = -1;
    ASSERT_EQ(_control->get_FeatureCount(&featureCount), S_OK);
    EXPECT_EQ(featureCount, 0);
}

TEST_F(ActiveXMapTest, FailedVectorDatasetLoadReportsThePath)
{
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    GdalEventSubscription subscription(control.Get());
    ASSERT_EQ(subscription.Result(), S_OK);
    const auto path = _directory.Path() / "missing.gpkg";
    const mwg::GdalEnvironment::QuietScope quiet;

    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_TRUE(PumpUntilGdalCompletion(
        *subscription.Sink(),
        operationId,
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));

    VARIANT_BOOL succeeded = VARIANT_TRUE;
    VARIANT_BOOL cancelled = VARIANT_TRUE;
    LONGLONG layerId = -1;
    BSTR rawSummary = nullptr;
    BSTR rawDiagnostics = nullptr;
    ASSERT_EQ(control->EndLoadVectorDataset(
        operationId,
        &succeeded,
        &cancelled,
        &layerId,
        &rawSummary,
        &rawDiagnostics), S_OK);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> summary(
        rawSummary,
        &SysFreeString);
    std::unique_ptr<wchar_t, decltype(&SysFreeString)> diagnostics(
        rawDiagnostics,
        &SysFreeString);
    EXPECT_EQ(succeeded, VARIANT_FALSE);
    EXPECT_EQ(cancelled, VARIANT_FALSE);
    EXPECT_EQ(layerId, 0);
    ASSERT_NE(summary, nullptr);
    EXPECT_NE(std::wstring(summary.get()).find(path.filename().wstring()), std::wstring::npos);
    ASSERT_NE(diagnostics, nullptr);
    EXPECT_NE(std::wstring(diagnostics.get()).find(path.filename().wstring()), std::wstring::npos);
    LONG layerCount = -1;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 0);
}

TEST_F(ActiveXMapTest, DestroyingControlDuringVectorLoadDoesNotAccessTheControlFromWorker)
{
    VectorPreparationBarrier barrier;
    ASSERT_TRUE(barrier.IsValid());
    using GetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    const auto setPreparationHook =
        reinterpret_cast<VectorPreparationHookSetter>(GetTestHookAddress(
            _module->Get(),
            "MapWinGISControlSetVectorPreparationHookForTesting"));
    if (setPreparationHook == nullptr)
    {
        GTEST_SKIP() << "MapWinGIS.ocx was built without MWG_ENABLE_ACTIVEX_TEST_HOOKS.";
    }
    ScopedVectorPreparationHook hookReset(setPreparationHook);
    setPreparationHook(&VectorPreparationBarrier::Notify, &barrier);

    const auto getClassObject = reinterpret_cast<GetClassObject>(
        GetProcAddress(_module->Get(), "DllGetClassObject"));
    ASSERT_NE(getClassObject, nullptr);
    ComPtr<IClassFactory> factory;
    ASSERT_EQ(getClassObject(
        __uuidof(MapWinGISControl),
        IID_PPV_ARGS(&factory)), S_OK);
    ComPtr<IMapWinGISControl5> control;
    ASSERT_EQ(factory->CreateInstance(
        nullptr,
        IID_PPV_ARGS(&control)), S_OK);

    const std::vector<mwg::Extent> rectangles{{0, 0, 2, 2}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "async-destroy.gpkg",
        rectangles);
    LONGLONG operationId = 0;
    ASSERT_EQ(control->BeginLoadVectorDataset(
        ATL::CComBSTR(path.c_str()),
        &operationId), S_OK);
    ASSERT_GT(operationId, 0);
    ASSERT_TRUE(barrier.WaitForStart(10000));
    control.Reset();
    ASSERT_TRUE(barrier.Release());
    ASSERT_TRUE(barrier.WaitForFinish(10000));
    EXPECT_EQ(barrier.ReleaseWaitResult(), WAIT_OBJECT_0);
    setPreparationHook(nullptr, nullptr);
}

TEST_F(ActiveXMapTest, ExposesStableLayerIdsAndMapNavigation)
{
    constexpr int width = 120;
    constexpr int height = 100;
    ASSERT_EQ(Resize(width, height), S_OK);

    ComPtr<IMapWinGISControl4> control;
    ASSERT_EQ(_control.As(&control), S_OK);

    LONG layerCount = -1;
    EXPECT_EQ(control->get_LayerCount(nullptr), E_POINTER);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 0);

    const std::vector<mwg::Extent> firstRectangle{{0, 0, 10, 10}};
    const auto firstPath = mwg::test::MakeRectanglesDataset(
        _directory.Path(),
        "navigation-first.gpkg",
        firstRectangle);
    LONGLONG firstLayerId = -1;
    EXPECT_EQ(control->LoadVectorDatasetEx(ATL::CComBSTR(firstPath.c_str()), nullptr), E_POINTER);
    EXPECT_EQ(control->GetLayerId(0, nullptr), E_POINTER);
    ASSERT_EQ(
        control->LoadVectorDatasetEx(
            ATL::CComBSTR(firstPath.c_str()),
            &firstLayerId),
        S_OK);
    EXPECT_GT(firstLayerId, 0);

    LONGLONG indexedLayerId = 0;
    ASSERT_EQ(control->GetLayerId(0, &indexedLayerId), S_OK);
    EXPECT_EQ(indexedLayerId, firstLayerId);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 1);

    ASSERT_EQ(LoadRectangles({{20, 0, 30, 10}}), S_OK);
    LONGLONG secondLayerId = 0;
    ASSERT_EQ(control->GetLayerId(1, &secondLayerId), S_OK);
    EXPECT_GT(secondLayerId, firstLayerId);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 2);

    LONGLONG failedLayerId = -1;
    EXPECT_EQ(control->LoadVectorDatasetEx(nullptr, &failedLayerId), E_INVALIDARG);
    EXPECT_EQ(failedLayerId, 0);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 2);
    EXPECT_EQ(control->GetLayerId(-1, &indexedLayerId), E_INVALIDARG);
    EXPECT_EQ(control->GetLayerId(2, &indexedLayerId), E_INVALIDARG);
    EXPECT_EQ(control->ZoomToLayer(0), E_INVALIDARG);
    EXPECT_EQ(control->ZoomToLayer(secondLayerId + 100), E_INVALIDARG);
    EXPECT_EQ(control->ZoomIn(1.0), E_INVALIDARG);
    EXPECT_EQ(control->ZoomOut(1.0), E_INVALIDARG);
    EXPECT_EQ(control->ZoomIn(std::numeric_limits<double>::quiet_NaN()), E_INVALIDARG);
    EXPECT_EQ(
        control->Pan(std::numeric_limits<double>::infinity(), 0.0),
        E_INVALIDARG);
    EXPECT_EQ(control->ZoomAt(0.0, 0.0, 0.0), E_INVALIDARG);

    BitmapSurface fitted(width, height);
    BitmapSurface zoomed(width, height);
    ASSERT_TRUE(fitted.IsValid());
    ASSERT_TRUE(zoomed.IsValid());
    mwg::Viewport expected(width, height);
    ASSERT_TRUE(expected.FitExtent({0, 0, 30, 10}, 12.0));
    const auto expectFeatureAt = [&](const mwg::MapPoint& point)
    {
        const auto screen = expected.MapToScreen(point);
        ASSERT_TRUE(screen.has_value());
        const auto pixel = mwg::ToPixel(*screen);
        ASSERT_TRUE(pixel.has_value());
        ASSERT_GE(pixel->x, 0);
        ASSERT_LT(pixel->x, width);
        ASSERT_GE(pixel->y, 0);
        ASSERT_LT(pixel->y, height);
        ExpectLayerFillNear(
            zoomed.Get(), pixel->x, pixel->y, control.Get(), 0);
    };

    ASSERT_EQ(control->FitToMap(), S_OK);
    ASSERT_EQ(Draw(fitted.Get(), width, height), S_OK);
    ASSERT_EQ(control->ZoomIn(2.0), S_OK);
    ASSERT_TRUE(expected.Zoom(2.0));
    ASSERT_EQ(Draw(zoomed.Get(), width, height), S_OK);
    EXPECT_TRUE(HasDifferentPixel(fitted.Get(), zoomed.Get(), width, height));
    expectFeatureAt({8, 5});

    ASSERT_EQ(control->ZoomOut(2.0), S_OK);
    ASSERT_TRUE(expected.ZoomOut(2.0));
    ASSERT_EQ(Draw(zoomed.Get(), width, height), S_OK);
    expectFeatureAt({2, 5});

    ASSERT_EQ(control->Pan(2.0, -1.0), S_OK);
    ASSERT_TRUE(expected.Pan(2.0, -1.0));
    ASSERT_EQ(Draw(zoomed.Get(), width, height), S_OK);
    expectFeatureAt({2, 5});

    ASSERT_EQ(control->ZoomAt(15.0, 47.0, 1.5), S_OK);
    ASSERT_TRUE(expected.ZoomAt({15.0, 47.0}, 1.5));
    ASSERT_EQ(Draw(zoomed.Get(), width, height), S_OK);
    expectFeatureAt({8.5, 5});

    ASSERT_EQ(control->ZoomToLayer(firstLayerId), S_OK);

    ASSERT_EQ(control->ClearLayers(), S_OK);
    EXPECT_EQ(control->ZoomToLayer(firstLayerId), E_INVALIDARG);
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 0);
    LONGLONG reloadedLayerId = 0;
    ASSERT_EQ(
        control->LoadVectorDatasetEx(
            ATL::CComBSTR(firstPath.c_str()),
            &reloadedLayerId),
        S_OK);
    EXPECT_GT(reloadedLayerId, secondLayerId);
    EXPECT_EQ(control->ZoomToLayer(firstLayerId), E_INVALIDARG);
}

TEST_F(ActiveXMapTest, ReportsAutomationErrorInformation)
{
    ComPtr<IMapWinGISControl4> control;
    ComPtr<ISupportErrorInfo> support;
    ASSERT_EQ(_control.As(&control), S_OK);
    ASSERT_EQ(_control.As(&support), S_OK);
    for (const IID* iid : {&__uuidof(IMapWinGISControl), &__uuidof(IMapWinGISControl2),
                           &__uuidof(IMapWinGISControl3), &__uuidof(IMapWinGISControl4),
                           &__uuidof(IMapWinGISControlGdal),
                           &__uuidof(IMapWinGISControlProjection),
                           &__uuidof(IMapWinGISControlTiles),
                           &__uuidof(IMapWinGISControlTiles2),
                           &__uuidof(IMapWinGISControlDiagnostics)})
    {
        EXPECT_EQ(support->InterfaceSupportsErrorInfo(*iid), S_OK);
    }
    EXPECT_EQ(support->InterfaceSupportsErrorInfo(IID_IUnknown), S_FALSE);

    ASSERT_EQ(control->ZoomIn(1.0), E_INVALIDARG);
    ComPtr<IErrorInfo> error;
    ASSERT_EQ(GetErrorInfo(0, &error), S_OK);
    GUID source{};
    ASSERT_EQ(error->GetGUID(&source), S_OK);
    EXPECT_TRUE(IsEqualIID(source, __uuidof(IMapWinGISControl4)));
    ATL::CComBSTR description;
    ASSERT_EQ(error->GetDescription(&description), S_OK);
    EXPECT_STREQ(description.m_str, L"Zoom factor must be a finite number above 1");

    ASSERT_EQ(control->ZoomToLayer(123), E_INVALIDARG);
    error.Reset();
    ASSERT_EQ(GetErrorInfo(0, &error), S_OK);
    ASSERT_EQ(error->GetGUID(&source), S_OK);
    EXPECT_TRUE(IsEqualIID(source, __uuidof(IMapWinGISControl4)));
    description.Empty();
    ASSERT_EQ(error->GetDescription(&description), S_OK);
    EXPECT_STREQ(description.m_str, L"Layer ID was not found");

    ASSERT_EQ(
        _control->LoadVectorDataset(
            ATL::CComBSTR((_directory.Path() / "missing.geojson").c_str())),
        E_FAIL);
    error.Reset();
    ASSERT_EQ(GetErrorInfo(0, &error), S_OK);
    ASSERT_EQ(error->GetGUID(&source), S_OK);
    EXPECT_TRUE(IsEqualIID(source, __uuidof(IMapWinGISControl)));
}

TEST_F(ActiveXMapTest, ExposesDiagnosticsAutomation)
{
    ComPtr<IMapWinGISControlDiagnostics> diagnostics;
    ASSERT_EQ(_control.As(&diagnostics), S_OK);
    ASSERT_EQ(diagnostics->ClearDiagnosticMessages(), S_OK);
    ASSERT_EQ(
        diagnostics->LogDiagnostic(ATL::CComBSTR(L"host diagnostic")),
        S_OK);

    SAFEARRAY* rawMessages = nullptr;
    ASSERT_EQ(
        diagnostics->DrainDiagnosticMessages(&rawMessages),
        S_OK);
    ASSERT_NE(rawMessages, nullptr);
    using SafeArrayPtr =
        std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)>;
    SafeArrayPtr messages(rawMessages, &SafeArrayDestroy);
    LONG lower = 0;
    LONG upper = -1;
    ASSERT_EQ(SafeArrayGetLBound(messages.get(), 1, &lower), S_OK);
    ASSERT_EQ(SafeArrayGetUBound(messages.get(), 1, &upper), S_OK);
    ASSERT_EQ(upper - lower, 0);

    BSTR text = nullptr;
    ASSERT_EQ(SafeArrayGetElement(messages.get(), &lower, &text), S_OK);
    ATL::CComBSTR retained(text);
    SysFreeString(text);
    EXPECT_STREQ(retained, L"host diagnostic");

    ASSERT_EQ(diagnostics->DrainDiagnosticMessages(&rawMessages), S_OK);
    EXPECT_EQ(rawMessages, nullptr);
    ASSERT_EQ(
        diagnostics->LogDiagnostic(ATL::CComBSTR(L"discarded")),
        S_OK);
    ASSERT_EQ(diagnostics->ClearDiagnosticMessages(), S_OK);
    ASSERT_EQ(diagnostics->DrainDiagnosticMessages(&rawMessages), S_OK);
    EXPECT_EQ(rawMessages, nullptr);
}

TEST_F(ActiveXMapTest, ExposesTileAutomationAndAttributionMetadata)
{
    ComPtr<IMapWinGISControlTiles> tiles;
    ASSERT_EQ(_control.As(&tiles), S_OK);

    VARIANT_BOOL visible = VARIANT_FALSE;
    ASSERT_EQ(tiles->get_TileLayerVisible(&visible), S_OK);
    EXPECT_EQ(visible, VARIANT_TRUE);
    ASSERT_EQ(tiles->put_TileLayerVisible(VARIANT_FALSE), S_OK);
    ASSERT_EQ(tiles->get_TileLayerVisible(&visible), S_OK);
    EXPECT_EQ(visible, VARIANT_FALSE);
    ASSERT_EQ(tiles->put_TileLayerVisible(VARIANT_TRUE), S_OK);

    ATL::CComBSTR text;
    ASSERT_EQ(tiles->get_TileProviderId(&text), S_OK);
    EXPECT_STREQ(text, L"openstreetmap");
    text.Empty();
    ASSERT_EQ(tiles->get_TileProviderName(&text), S_OK);
    EXPECT_STREQ(text, L"OpenStreetMap Standard");
    text.Empty();
    ASSERT_EQ(tiles->get_TileAttribution(&text), S_OK);
    EXPECT_STREQ(text, L"\u00A9 OpenStreetMap contributors");
    text.Empty();
    ASSERT_EQ(tiles->get_TileAttributionUrl(&text), S_OK);
    EXPECT_STREQ(text, L"https://www.openstreetmap.org/copyright");

    LONG zoom = 10;
    ASSERT_EQ(tiles->get_TileZoom(&zoom), S_OK);
    EXPECT_EQ(zoom, -1);

    LONGLONG bytes = 0;
    ASSERT_EQ(tiles->put_TileMemoryCacheBytes(1234), S_OK);
    ASSERT_EQ(tiles->get_TileMemoryCacheBytes(&bytes), S_OK);
    EXPECT_EQ(bytes, 1234);
    ASSERT_EQ(tiles->put_TileDiskCacheBytes(5678), S_OK);
    ASSERT_EQ(tiles->get_TileDiskCacheBytes(&bytes), S_OK);
    EXPECT_EQ(bytes, 5678);
    EXPECT_EQ(tiles->put_TileMemoryCacheBytes(-1), E_INVALIDARG);
    EXPECT_EQ(tiles->put_TileDiskCacheBytes(-1), E_INVALIDARG);
#if SIZE_MAX < LLONG_MAX
    const LONGLONG overSize =
        static_cast<LONGLONG>(
            static_cast<unsigned long long>(SIZE_MAX) + 1U);
    EXPECT_EQ(tiles->put_TileMemoryCacheBytes(overSize), E_INVALIDARG);
    EXPECT_EQ(tiles->put_TileDiskCacheBytes(overSize), E_INVALIDARG);
#endif

    const std::filesystem::path cachePath =
        _directory.Path() / "automation-tiles.sqlite";
    ASSERT_EQ(
        tiles->put_TileDiskCachePath(ATL::CComBSTR(cachePath.c_str())),
        S_OK);
    text.Empty();
    ASSERT_EQ(tiles->get_TileDiskCachePath(&text), S_OK);
    EXPECT_STREQ(text, cachePath.c_str());
    ASSERT_EQ(tiles->ClearTileCache(), S_OK);
    EXPECT_TRUE(std::filesystem::exists(cachePath));
    ASSERT_EQ(
        tiles->put_TileDiskCachePath(ATL::CComBSTR(L"")),
        S_OK);

    struct TileMember
    {
        const wchar_t* name;
        DISPID id;
    };
    const TileMember members[]{
        {L"TileLayerVisible", 1},
        {L"TileProviderId", 2},
        {L"TileProviderName", 3},
        {L"TileZoom", 4},
        {L"TileMemoryCacheBytes", 5},
        {L"TileDiskCacheBytes", 6},
        {L"TileDiskCachePath", 7},
        {L"ClearTileCache", 8},
        {L"TileAttribution", 9},
        {L"TileAttributionUrl", 10},
    };
    for (const TileMember& member : members)
    {
        DISPID dispatchId = 0;
        std::wstring memberName(member.name);
        LPOLESTR name = memberName.data();
        ASSERT_EQ(
            tiles->GetIDsOfNames(
                IID_NULL,
                &name,
                1,
                LOCALE_USER_DEFAULT,
                &dispatchId),
            S_OK) << member.name;
        EXPECT_EQ(dispatchId, member.id) << member.name;
    }
}

TEST_F(ActiveXMapTest, ExposesVersionedTileProviderAutomation)
{
    ComPtr<IMapWinGISControlTiles2> tiles;
    ComPtr<IMapWinGISControlTiles> legacyTiles;
    ASSERT_EQ(_control.As(&tiles), S_OK);
    ASSERT_EQ(_control.As(&legacyTiles), S_OK);

    LONG count = 0;
    ASSERT_EQ(tiles->get_TileProviderCount(&count), S_OK);
    EXPECT_EQ(count, 1);
    ATL::CComBSTR providerId;
    ASSERT_EQ(tiles->GetTileProviderId(0, &providerId), S_OK);
    EXPECT_STREQ(providerId, L"openstreetmap");
    EXPECT_EQ(tiles->GetTileProviderId(-1, &providerId), E_INVALIDARG);
    EXPECT_EQ(tiles->GetTileProviderId(1, &providerId), E_INVALIDARG);

    EXPECT_EQ(
        tiles->RegisterTileProvider(
            ATL::CComBSTR(L"invalid"),
            ATL::CComBSTR(L"Invalid"),
            ATL::CComBSTR(L"http://tiles.example.test:443/{z}/{x}/{y}.png"),
            3857,
            TileAddressingXyz,
            3,
            7,
            ATL::CComBSTR(L""),
            ATL::CComBSTR(L"")),
        E_INVALIDARG);

    const auto registerCustom = [&tiles]()
    {
        return tiles->RegisterTileProvider(
            ATL::CComBSTR(L"custom"),
            ATL::CComBSTR(L"Custom"),
            ATL::CComBSTR(L"https://tiles.example.test/{z}/{x}/{y}.png"),
            3857,
            TileAddressingXyz,
            3,
            7,
            ATL::CComBSTR(L"Custom attribution"),
            ATL::CComBSTR(L""));
    };
    ASSERT_EQ(registerCustom(), S_OK);
    EXPECT_EQ(registerCustom(), E_INVALIDARG);
    ASSERT_EQ(tiles->get_TileProviderCount(&count), S_OK);
    EXPECT_EQ(count, 2);
    providerId.Empty();
    ASSERT_EQ(tiles->GetTileProviderId(0, &providerId), S_OK);
    EXPECT_STREQ(providerId, L"custom");

    ASSERT_EQ(tiles->SelectTileProvider(ATL::CComBSTR(L"custom")), S_OK);
    EXPECT_EQ(tiles->SelectTileProvider(ATL::CComBSTR(L"custom")), S_OK);
    EXPECT_EQ(
        tiles->SelectTileProvider(ATL::CComBSTR(L"missing")),
        E_INVALIDARG);
    providerId.Empty();
    ASSERT_EQ(legacyTiles->get_TileProviderId(&providerId), S_OK);
    EXPECT_STREQ(providerId, L"custom");

    LONG zoom = -1;
    ASSERT_EQ(tiles->put_TileZoomMin(30), S_OK);
    ASSERT_EQ(tiles->get_TileZoomMin(&zoom), S_OK);
    EXPECT_EQ(zoom, 30);
    ASSERT_EQ(tiles->put_TileZoomMin(-1), S_OK);
    ASSERT_EQ(tiles->put_TileZoomMax(1), S_OK);
    ASSERT_EQ(tiles->get_TileZoomMax(&zoom), S_OK);
    EXPECT_EQ(zoom, 1);
    EXPECT_EQ(tiles->put_TileZoomMin(-2), E_INVALIDARG);
    EXPECT_EQ(tiles->put_TileZoomMax(-2), E_INVALIDARG);
    ASSERT_EQ(tiles->put_TileZoomMax(-1), S_OK);
    ASSERT_EQ(tiles->put_TileZoomMin(5), S_OK);
    EXPECT_EQ(tiles->put_TileZoomMax(4), E_INVALIDARG);
    ASSERT_EQ(tiles->put_TileZoomMin(-1), S_OK);

    struct Member
    {
        const wchar_t* name;
        DISPID id;
    };
    const Member members[]{
        {L"TileProviderCount", 11},
        {L"GetTileProviderId", 12},
        {L"SelectTileProvider", 13},
        {L"RegisterTileProvider", 14},
        {L"TileZoomMin", 15},
        {L"TileZoomMax", 16},
    };
    for (const Member& member : members)
    {
        DISPID dispatchId = 0;
        std::wstring name(member.name);
        LPOLESTR namePointer = name.data();
        ASSERT_EQ(
            tiles->GetIDsOfNames(
                IID_NULL,
                &namePointer,
                1,
                LOCALE_USER_DEFAULT,
                &dispatchId),
            S_OK) << member.name;
        EXPECT_EQ(dispatchId, member.id) << member.name;
    }
}

TEST_F(ActiveXMapTest, ShowsAttributionWhenTheTileLayerIsHidden)
{
    ComPtr<IMapWinGISControlTiles> tiles;
    ComPtr<IMapWinGISControlProjection> projection;
    ASSERT_EQ(_control.As(&tiles), S_OK);
    ASSERT_EQ(_control.As(&projection), S_OK);
    ASSERT_EQ(tiles->put_TileLayerVisible(VARIANT_FALSE), S_OK);
    ASSERT_EQ(
        projection->put_MapProjection(
            ATL::CComBSTR(
                mwg::Projection::FromEpsg(3857).ExportToWkt().c_str())),
        S_OK);
    ASSERT_EQ(Resize(240, 120), S_OK);
    BitmapSurface surface(240, 120);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 240, 120), S_OK);

    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    const CMapWinGISControl& native =
        Access::Control(_control.Get());
    ASSERT_TRUE(Access::TileAttributionVisible(native));
    const RECT badge = Access::TileAttributionBounds(native);
    EXPECT_GT(badge.right, badge.left);
    EXPECT_GT(badge.bottom, badge.top);
    EXPECT_GE(badge.left, 0);
    EXPECT_LE(badge.right, 240);
    EXPECT_GE(badge.top, 0);
    EXPECT_LE(badge.bottom, 120);

    const COLORREF background = ::GetSysColor(COLOR_WINDOW);
    bool changedPixel = false;
    for (LONG y = badge.top; y < badge.bottom && !changedPixel; ++y)
    {
        for (LONG x = badge.left; x < badge.right; ++x)
        {
            if (::GetPixel(surface.Get(), x, y) != background)
            {
                changedPixel = true;
                break;
            }
        }
    }
    EXPECT_TRUE(changedPixel);

    ComPtr<IAccessible> accessible;
    ASSERT_EQ(_control.As(&accessible), S_OK);
    long childCount = 0;
    ASSERT_EQ(accessible->get_accChildCount(&childCount), S_OK);
    EXPECT_EQ(childCount, 1);
    VARIANT child;
    ::VariantInit(&child);
    child.vt = VT_I4;
    child.lVal = 1;
    VARIANT role;
    ::VariantInit(&role);
    ASSERT_EQ(accessible->get_accRole(child, &role), S_OK);
    EXPECT_EQ(role.lVal, ROLE_SYSTEM_LINK);
    ATL::CComBSTR action;
    ASSERT_EQ(
        accessible->get_accDefaultAction(child, &action), S_OK);
    EXPECT_STREQ(action, L"Open");
    ASSERT_EQ(
        accessible->accSelect(SELFLAG_TAKEFOCUS, child), S_OK);
    VARIANT focus;
    ::VariantInit(&focus);
    ASSERT_EQ(accessible->get_accFocus(&focus), S_OK);
    EXPECT_EQ(focus.lVal, 1);

    using SetOpenFailure = void(__cdecl*)(bool) noexcept;
    const auto setOpenFailure = reinterpret_cast<SetOpenFailure>(
        GetTestHookAddress(
            _module->Get(),
            "MapWinGISControlSetTileAttributionOpenFailureForTesting"));
    if (setOpenFailure == nullptr)
    {
        GTEST_SKIP() <<
            "MapWinGIS.ocx was built without MWG_ENABLE_ACTIVEX_TEST_HOOKS.";
    }
    setOpenFailure(true);
    LRESULT result = 0;
    const POINT badgeCenter{
        (badge.left + badge.right) / 2,
        (badge.top + badge.bottom) / 2};
    const HRESULT messageResult = _window->OnWindowMessage(
        WM_LBUTTONDOWN,
        0,
        MAKELPARAM(badgeCenter.x, badgeCenter.y),
        &result);
    setOpenFailure(false);
    ASSERT_EQ(messageResult, S_OK);
    EXPECT_EQ(result, 0);
    EXPECT_FALSE(Access::IsPanning(native));
    EXPECT_FALSE(Access::IsMouseZooming(native));
    EXPECT_EQ(::GetCapture(), nullptr);

    ComPtr<IOleInPlaceActiveObject> active;
    ASSERT_EQ(_control.As(&active), S_OK);
    MSG key{};
    key.message = WM_KEYDOWN;
    key.wParam = VK_TAB;
    LRESULT focusResult = 0;
    ASSERT_TRUE(SUCCEEDED(
        _window->OnWindowMessage(
            WM_KILLFOCUS, 0, 0, &focusResult)));
    EXPECT_FALSE(Access::TileAttributionFocused(native));
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_TRUE(Access::TileAttributionFocused(native));
    EXPECT_EQ(active->TranslateAccelerator(&key), S_FALSE);
    EXPECT_TRUE(Access::TileAttributionFocused(native));
    {
        const ScopedShiftKey shift;
        ASSERT_TRUE(shift.IsValid());
        EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
        EXPECT_FALSE(Access::TileAttributionFocused(native));
        ASSERT_TRUE(SUCCEEDED(
            _window->OnWindowMessage(
                WM_SETFOCUS, 0, 0, &focusResult)));
        EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
        EXPECT_TRUE(Access::TileAttributionFocused(native));
    }

    setOpenFailure(true);
    EXPECT_EQ(
        accessible->accDoDefaultAction(child), E_FAIL);
    key.wParam = VK_RETURN;
    key.lParam = 0;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    key.lParam = 0x40000000L;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    setOpenFailure(false);

    ComPtr<IMapWinGISControl6> modes;
    ASSERT_EQ(_control.As(&modes), S_OK);
    ASSERT_EQ(modes->put_MouseMode(1), S_OK);
    ASSERT_TRUE(SUCCEEDED(
        _window->OnWindowMessage(
            WM_KILLFOCUS, 0, 0, &focusResult)));
    key.wParam = VK_SPACE;
    key.lParam = 0;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_EQ(
        Access::EffectiveMouseMode(native),
        mwg::activex::MouseMode::Pan);
    key.wParam = VK_TAB;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_TRUE(Access::TileAttributionFocused(native));
    key.message = WM_KEYUP;
    key.wParam = VK_SPACE;
    EXPECT_EQ(active->TranslateAccelerator(&key), S_OK);
    EXPECT_EQ(
        Access::EffectiveMouseMode(native),
        mwg::activex::MouseMode::ZoomIn);

    MSG dialogKey{};
    dialogKey.message = WM_KEYDOWN;
    dialogKey.wParam = VK_TAB;
    ASSERT_EQ(
        _window->OnWindowMessage(
            WM_GETDLGCODE,
            0,
            reinterpret_cast<LPARAM>(&dialogKey),
            &result),
        S_OK);
    EXPECT_EQ(result, 0);

    ASSERT_EQ(
        _window->OnWindowMessage(
            WM_GETOBJECT,
            0,
            static_cast<LPARAM>(static_cast<DWORD>(OBJID_CLIENT)),
            &result),
        S_OK);
    EXPECT_NE(result, 0);

    VARIANT invalidChild;
    ::VariantInit(&invalidChild);
    invalidChild.vt = VT_I4;
    invalidChild.lVal = 999;
    BSTR untouchedName = reinterpret_cast<BSTR>(1);
    EXPECT_EQ(
        accessible->get_accName(invalidChild, &untouchedName),
        E_INVALIDARG);
    EXPECT_EQ(untouchedName, nullptr);

    ASSERT_EQ(projection->put_MapProjection(ATL::CComBSTR(L"")), S_OK);
    ASSERT_EQ(Draw(surface.Get(), 240, 120), S_OK);
    EXPECT_FALSE(Access::TileAttributionVisible(native));
}

TEST_F(ActiveXMapTest, WrapsAttributionWithinANarrowControl)
{
    ComPtr<IMapWinGISControlTiles> tiles;
    ComPtr<IMapWinGISControlProjection> projection;
    ASSERT_EQ(_control.As(&tiles), S_OK);
    ASSERT_EQ(_control.As(&projection), S_OK);
    ASSERT_EQ(
        tiles->put_TileLayerVisible(VARIANT_FALSE), S_OK);
    ASSERT_EQ(
        projection->put_MapProjection(
            ATL::CComBSTR(
                mwg::Projection::FromEpsg(3857).ExportToWkt().c_str())),
        S_OK);
    ASSERT_EQ(Resize(80, 80), S_OK);
    BitmapSurface surface(80, 80);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 80, 80), S_OK);

    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    const CMapWinGISControl& native = Access::Control(_control.Get());
    ASSERT_TRUE(Access::TileAttributionVisible(native));
    const RECT badge = Access::TileAttributionBounds(native);
    EXPECT_GE(badge.left, 0);
    EXPECT_LE(badge.right, 80);
    EXPECT_GE(badge.top, 0);
    EXPECT_LE(badge.bottom, 80);
    EXPECT_GT(badge.bottom - badge.top, 24);
}

TEST_F(ActiveXMapTest, ExposesProjectionAutomationAndReprojectsDisplay)
{
    ComPtr<IMapWinGISControlProjection> projection;
    ComPtr<IMapWinGISControl4> control;
    ComPtr<IMapWinGISControlTiles> tiles;
    ASSERT_EQ(_control.As(&projection), S_OK);
    ASSERT_EQ(_control.As(&control), S_OK);
    ASSERT_EQ(_control.As(&tiles), S_OK);

    LONG epsg = 0;
    ATL::CComBSTR wkt(L"unchanged");
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, -1);
    ASSERT_EQ(projection->get_MapProjection(&wkt), S_OK);
    EXPECT_EQ(wkt.Length(), 0U);

    const auto path = mwg::test::MakeSampleShapefile(
        _directory.Path(), "projection");
    VARIANT_BOOL matchesMapProjection = VARIANT_TRUE;
    ASSERT_EQ(projection->ProbeVectorProjection(
        ATL::CComBSTR(path.c_str()),
        &epsg,
        &wkt,
        &matchesMapProjection), S_OK);
    EXPECT_EQ(epsg, 28992);
    EXPECT_GT(wkt.Length(), 0U);
    EXPECT_EQ(matchesMapProjection, VARIANT_FALSE);

    LONGLONG layerId = 0;
    ASSERT_EQ(control->LoadVectorDatasetEx(
        ATL::CComBSTR(path.c_str()), &layerId), S_OK);
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, 28992);
    ASSERT_EQ(projection->LayerEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, 28992);
    ASSERT_EQ(projection->LayerProjection(layerId, &wkt), S_OK);
    EXPECT_GT(wkt.Length(), 0U);
    ASSERT_EQ(projection->LayerDisplayProjection(layerId, &wkt), S_OK);
    EXPECT_EQ(wkt.Length(), 0U);
    ASSERT_EQ(projection->LayerDisplayEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, -1);
    ASSERT_EQ(projection->ProbeVectorProjection(
        ATL::CComBSTR(path.c_str()),
        &epsg,
        &wkt,
        &matchesMapProjection), S_OK);
    EXPECT_EQ(matchesMapProjection, VARIANT_TRUE);

    const std::string wgs84 =
        mwg::Projection::FromEpsg(4326).ExportToWkt();
    ASSERT_EQ(
        tiles->put_TileLayerVisible(VARIANT_FALSE), S_OK);
    ASSERT_EQ(
        projection->put_MapProjection(ATL::CComBSTR(wgs84.c_str())),
        S_OK);
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, 4326);
    ASSERT_EQ(Resize(120, 100), S_OK);
    BitmapSurface projectedSurface(120, 100);
    ASSERT_TRUE(projectedSurface.IsValid());
    ASSERT_EQ(Draw(projectedSurface.Get(), 120, 100), S_OK);
    LONG tileZoom = -1;
    ASSERT_EQ(tiles->get_TileZoom(&tileZoom), S_OK);
    EXPECT_EQ(tileZoom, -1);
    EXPECT_TRUE(
        mwg::activex::testing::MapWinGISControlTestAccess::TileLayerEnabled(
            mwg::activex::testing::MapWinGISControlTestAccess::Control(
                _control.Get())));
    ASSERT_EQ(projection->ReprojectLayer(layerId), S_OK);
    ASSERT_EQ(projection->LayerEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, 28992);
    ASSERT_EQ(projection->LayerDisplayEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, 4326);
    ASSERT_EQ(projection->LayerDisplayProjection(layerId, &wkt), S_OK);
    EXPECT_GT(wkt.Length(), 0U);
    EXPECT_TRUE(mwg::activex::testing::
        MapWinGISControlTestAccess::LayerHasDisplayProjection(
            mwg::activex::testing::MapWinGISControlTestAccess::Control(
                _control.Get()),
            mwg::LayerId{static_cast<std::uint64_t>(layerId)}));

    ASSERT_EQ(projection->ClearLayerReprojection(layerId), S_OK);
    ASSERT_EQ(projection->LayerDisplayEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, -1);
    ASSERT_EQ(projection->LayerDisplayProjection(layerId, &wkt), S_OK);
    EXPECT_EQ(wkt.Length(), 0U);
    EXPECT_FALSE(mwg::activex::testing::
        MapWinGISControlTestAccess::LayerHasDisplayProjection(
            mwg::activex::testing::MapWinGISControlTestAccess::Control(
                _control.Get()),
            mwg::LayerId{static_cast<std::uint64_t>(layerId)}));

    ASSERT_EQ(projection->put_MapProjection(ATL::CComBSTR(L"")), S_OK);
    EXPECT_FALSE(
        mwg::activex::testing::MapWinGISControlTestAccess::CacheValid(
            mwg::activex::testing::MapWinGISControlTestAccess::Control(
                _control.Get())));
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, -1);
    EXPECT_EQ(projection->LayerEpsg(layerId + 100, &epsg), E_INVALIDARG);
    EXPECT_EQ(projection->ReprojectLayer(layerId), E_INVALIDARG);
}

TEST_F(ActiveXMapTest, AClearedMapTakesTheNextLayerProjectionAfterAProjectionReset)
{
    ComPtr<IMapWinGISControlProjection> projection;
    ComPtr<IMapWinGISControl4> control;
    ASSERT_EQ(_control.As(&projection), S_OK);
    ASSERT_EQ(_control.As(&control), S_OK);

    const auto path = mwg::test::MakeSampleShapefile(
        _directory.Path(), "cleared");
    LONGLONG layerId = 0;
    ASSERT_EQ(control->LoadVectorDatasetEx(
        ATL::CComBSTR(path.c_str()), &layerId), S_OK);
    const std::string wgs84 =
        mwg::Projection::FromEpsg(4326).ExportToWkt();
    ASSERT_EQ(
        projection->put_MapProjection(ATL::CComBSTR(wgs84.c_str())),
        S_OK);

    // Clearing layers keeps the map projection; the host resets it.
    ASSERT_EQ(control->ClearLayers(), S_OK);
    LONG epsg = 0;
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, 4326);
    ASSERT_EQ(projection->put_MapProjection(ATL::CComBSTR(L"")), S_OK);
    ATL::CComBSTR wkt(L"unchanged");
    ASSERT_EQ(projection->get_MapProjection(&wkt), S_OK);
    EXPECT_EQ(wkt.Length(), 0U);

    ASSERT_EQ(control->LoadVectorDatasetEx(
        ATL::CComBSTR(path.c_str()), &layerId), S_OK);
    ASSERT_EQ(projection->get_MapEpsg(&epsg), S_OK);
    EXPECT_EQ(epsg, 28992);
    ASSERT_EQ(projection->LayerDisplayEpsg(layerId, &epsg), S_OK);
    EXPECT_EQ(epsg, -1);
    VARIANT_BOOL matchesMapProjection = VARIANT_FALSE;
    ASSERT_EQ(projection->ProbeVectorProjection(
        ATL::CComBSTR(path.c_str()),
        &epsg,
        &wkt,
        &matchesMapProjection), S_OK);
    EXPECT_EQ(matchesMapProjection, VARIANT_TRUE);
}

TEST_F(ActiveXMapTest, AnEmptyFrameAfterClearingKeepsThePreferenceButReportsNoBackend)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(ATL::CComBSTR(L"GDI")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"GDI");

    ASSERT_EQ(_control->ClearLayers(), S_OK);
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    backend.Empty();
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"Not rendered");
    ATL::CComBSTR status;
    ASSERT_EQ(_control->get_RenderingStatus(&status), S_OK);
    EXPECT_STREQ(status, L"There are no layers to render.");
    ATL::CComBSTR preference;
    ASSERT_EQ(_control->get_RenderingBackendPreference(&preference), S_OK);
    EXPECT_STREQ(preference, L"GDI");

    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    backend.Empty();
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"GDI");
}

TEST_F(ActiveXMapTest, AnEmptyFrameBeforeAnyRenderKeepsTheInitialStatus)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);

    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"Not rendered");
    ATL::CComBSTR status;
    ASSERT_EQ(_control->get_RenderingStatus(&status), S_OK);
    EXPECT_STREQ(status, L"Rendering has not been attempted.");
}

TEST_F(ActiveXMapTest, AnEmptyFrameWithALayerWithoutGeometryReportsWhyNothingWasDrawn)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(ATL::CComBSTR(L"GDI")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);

    ASSERT_EQ(_control->ClearLayers(), S_OK);
    ASSERT_EQ(LoadRectangles({}), S_OK);
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"Not rendered");
    ATL::CComBSTR status;
    ASSERT_EQ(_control->get_RenderingStatus(&status), S_OK);
    EXPECT_STREQ(
        status,
        L"No layer was rendered; every layer is hidden or has no geometry to draw.");
}

TEST_F(ActiveXMapTest, AnEmptyPrintDrawKeepsTheInteractiveRenderingStatus)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(ATL::CComBSTR(L"GDI")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR status;
    ASSERT_EQ(_control->get_RenderingStatus(&status), S_OK);
    const std::wstring interactiveStatus(status, status.Length());

    // A draw at another size, such as a print, must not report its empty
    // frame as the on-screen status.
    ASSERT_EQ(_control->ClearLayers(), S_OK);
    BitmapSurface printSurface(240, 200);
    ASSERT_TRUE(printSurface.IsValid());
    ASSERT_EQ(Draw(printSurface.Get(), 240, 200), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"GDI");
    status.Empty();
    ASSERT_EQ(_control->get_RenderingStatus(&status), S_OK);
    EXPECT_STREQ(status, interactiveStatus.c_str());
}

TEST_F(ActiveXMapTest, NavigationSucceedsWhenThereIsNoViewToChange)
{
    ComPtr<IMapWinGISControl4> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    EXPECT_EQ(control->FitToMap(), S_OK);
    EXPECT_EQ(control->ZoomIn(2), S_OK);
    EXPECT_EQ(control->ZoomOut(2), S_OK);
    EXPECT_EQ(control->Pan(1, 1), S_OK);
    EXPECT_EQ(control->ZoomAt(0, 0, 2), S_OK);
}

TEST_F(ActiveXMapTest, ExposesLayerManagementMetadataMutationsAndEvents)
{
    struct LayerEventObservation final
    {
        IMapWinGISControl7* control = nullptr;
        std::vector<std::pair<LONG, LONGLONG>> state;

        static HRESULT Observe(
            void* const context,
            const DISPID eventId) noexcept
        {
            if (eventId != 3 && eventId != 8)
            {
                return S_OK;
            }

            auto& observation =
                *static_cast<LayerEventObservation*>(context);
            LONG layerCount = -1;
            const HRESULT layerResult =
                observation.control->get_LayerCount(&layerCount);
            if (FAILED(layerResult))
            {
                return layerResult;
            }
            LONGLONG featureCount = -1;
            const HRESULT featureResult =
                observation.control->get_FeatureCount(&featureCount);
            if (FAILED(featureResult))
            {
                return featureResult;
            }
            try
            {
                observation.state.emplace_back(layerCount, featureCount);
                return S_OK;
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
        }
    };

    GdalEventSubscription events(_control.Get());
    ASSERT_EQ(events.Result(), S_OK);
    ComPtr<IMapWinGISControl7> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    LayerEventObservation observation{control.Get()};
    events.Sink()->SetLayerEventCallback(
        &LayerEventObservation::Observe,
        &observation);
    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    ASSERT_EQ(LoadRectangles({{2, 2, 3, 3}}), S_OK);

    LONGLONG first = 0;
    LONGLONG second = 0;
    ASSERT_EQ(control->GetLayerId(0, &first), S_OK);
    ASSERT_EQ(control->GetLayerId(1, &second), S_OK);

    ATL::CComBSTR name;
    ASSERT_EQ(control->GetLayerName(first, &name), S_OK);
    EXPECT_STREQ(name, L"rectangles");
    ASSERT_EQ(control->SetLayerName(first, ATL::CComBSTR(L"Roads")), S_OK);
    name.Empty();
    ASSERT_EQ(control->GetLayerName(first, &name), S_OK);
    EXPECT_STREQ(name, L"Roads");
    EXPECT_EQ(control->SetLayerName(first, nullptr), E_INVALIDARG);
    EXPECT_EQ(control->SetLayerName(first, ATL::CComBSTR(L"")), E_INVALIDARG);

    VARIANT_BOOL visible = VARIANT_FALSE;
    ASSERT_EQ(control->GetLayerVisible(first, &visible), S_OK);
    EXPECT_EQ(visible, VARIANT_TRUE);
    ASSERT_EQ(control->SetLayerVisible(first, VARIANT_FALSE), S_OK);
    ASSERT_EQ(control->GetLayerVisible(first, &visible), S_OK);
    EXPECT_EQ(visible, VARIANT_FALSE);

    LONG position = -1;
    ASSERT_EQ(control->GetLayerPosition(first, &position), S_OK);
    EXPECT_EQ(position, 0);
    ASSERT_EQ(control->MoveLayer(first, 1), S_OK);
    ASSERT_EQ(control->GetLayerPosition(first, &position), S_OK);
    EXPECT_EQ(position, 1);
    EXPECT_EQ(control->MoveLayer(first, 1), S_OK);
    EXPECT_EQ(control->MoveLayer(first, 2), E_INVALIDARG);
    EXPECT_EQ(control->MoveLayer(0, 0), E_INVALIDARG);

    LONG geometryType = 0;
    ASSERT_EQ(control->GetLayerGeometryType(first, &geometryType), S_OK);
    EXPECT_EQ(geometryType, static_cast<LONG>(mwg::ShapeType::Polygon));
    LONGLONG featureCount = -1;
    ASSERT_EQ(control->GetLayerFeatureCount(first, &featureCount), S_OK);
    EXPECT_EQ(featureCount, 1);
    ATL::CComBSTR sourcePath;
    ASSERT_EQ(control->GetLayerSourcePath(first, &sourcePath), S_OK);
    EXPECT_GT(sourcePath.Length(), 0U);
    LayerKind kind{};
    ASSERT_EQ(control->GetLayerKind(first, &kind), S_OK);
    EXPECT_EQ(kind, LayerKindVector);

    ASSERT_EQ(control->RemoveLayer(second), S_OK);
    EXPECT_EQ(control->RemoveLayer(second), E_INVALIDARG);
    LONG layerCount = -1;
    ASSERT_EQ(control->get_LayerCount(&layerCount), S_OK);
    EXPECT_EQ(layerCount, 1);
    LONGLONG totalFeatures = -1;
    ASSERT_EQ(control->get_FeatureCount(&totalFeatures), S_OK);
    EXPECT_EQ(totalFeatures, 1);
    ASSERT_EQ(control->ClearLayers(), S_OK);

    const std::vector<GdalEventSink::LayerEvent> layerEvents =
        events.Sink()->LayerEvents();
    ASSERT_EQ(layerEvents.size(), 7U);
    EXPECT_EQ(layerEvents[0].eventId, 3);
    EXPECT_EQ(layerEvents[0].layerId, first);
    EXPECT_EQ(layerEvents[0].firstPosition, 0);
    EXPECT_EQ(layerEvents[1].eventId, 3);
    EXPECT_EQ(layerEvents[1].layerId, second);
    EXPECT_EQ(layerEvents[1].firstPosition, 1);
    EXPECT_EQ(layerEvents[2].eventId, 7);
    EXPECT_EQ(layerEvents[2].layerId, first);
    EXPECT_EQ(layerEvents[3].eventId, 6);
    EXPECT_EQ(layerEvents[3].visible, VARIANT_FALSE);
    EXPECT_EQ(layerEvents[4].eventId, 5);
    EXPECT_EQ(layerEvents[4].firstPosition, 0);
    EXPECT_EQ(layerEvents[4].secondPosition, 1);
    EXPECT_EQ(layerEvents[5].eventId, 4);
    EXPECT_EQ(layerEvents[5].layerId, second);
    EXPECT_EQ(layerEvents[5].firstPosition, 0);
    EXPECT_EQ(layerEvents[6].eventId, 8);
    EXPECT_EQ(
        observation.state,
        (std::vector<std::pair<LONG, LONGLONG>>{
            {1, 1}, {2, 2}, {0, 0}}));
}

TEST_F(ActiveXMapTest, ExposesGeneratedLayerDrawingOptionsInOneSnapshot)
{
    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    ComPtr<IMapWinGISControl4> map;
    ASSERT_EQ(_control.As(&map), S_OK);
    LONGLONG layerId = 0;
    ASSERT_EQ(map->GetLayerId(0, &layerId), S_OK);
    ComPtr<IMapWinGISControlLayerStyle> style;
    ASSERT_EQ(_control.As(&style), S_OK);

    OLE_COLOR fillColor{};
    LONG fillTransparency = -1;
    VARIANT_BOOL fillVisible = VARIANT_FALSE;
    OLE_COLOR outlineColor{};
    LONG outlineTransparency = -1;
    LONG outlineWidth = -1;
    VARIANT_BOOL outlineVisible = VARIANT_FALSE;
    LONG lineWidth = -1;
    VARIANT_BOOL lineVisible = VARIANT_FALSE;
    LONG pointDiameter = -1;
    LONG pointOutlineWidth = -1;
    VARIANT_BOOL pointVisible = VARIANT_FALSE;
    ASSERT_EQ(style->GetLayerDrawingOptions(
                  layerId,
                  &fillColor,
                  &fillTransparency,
                  &fillVisible,
                  &outlineColor,
                  &outlineTransparency,
                  &outlineWidth,
                  &outlineVisible,
                  &lineWidth,
                  &lineVisible,
                  &pointDiameter,
                  &pointOutlineWidth,
                  &pointVisible),
              S_OK);

    EXPECT_NE(fillColor, outlineColor);
    EXPECT_EQ(fillTransparency, 204);
    EXPECT_EQ(outlineTransparency, 230);
    EXPECT_EQ(fillVisible, VARIANT_TRUE);
    EXPECT_EQ(outlineVisible, VARIANT_TRUE);
    EXPECT_GT(outlineWidth, 0);
    EXPECT_GT(lineWidth, 0);
    EXPECT_GT(pointDiameter, 0);
    EXPECT_GE(pointOutlineWidth, 0);
    EXPECT_EQ(pointVisible, VARIANT_TRUE);
}

TEST_F(ActiveXMapTest, MutatesLayerDrawingOptionsAndRaisesStyleEvent)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(ATL::CComBSTR(L"GDI")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    ComPtr<IMapWinGISControl4> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    LONGLONG layerId = 0;
    ASSERT_EQ(control->GetLayerId(0, &layerId), S_OK);
    ComPtr<IMapWinGISControlLayerStyle2> style;
    ASSERT_EQ(_control.As(&style), S_OK);
    GdalEventSubscription events(_control.Get());
    ASSERT_EQ(events.Result(), S_OK);

    const HRESULT changed = style->SetLayerDrawingOptions(
        layerId,
        RGB(245, 40, 25),
        0,
        VARIANT_TRUE,
        RGB(70, 10, 5),
        64,
        5,
        VARIANT_TRUE,
        3,
        VARIANT_TRUE,
        11,
        2,
        VARIANT_TRUE);
    ASSERT_EQ(changed, S_OK);

    OLE_COLOR fillColor{};
    LONG fillTransparency = -1;
    VARIANT_BOOL fillVisible = VARIANT_FALSE;
    OLE_COLOR outlineColor{};
    LONG outlineTransparency = -1;
    LONG outlineWidth = -1;
    VARIANT_BOOL outlineVisible = VARIANT_FALSE;
    LONG lineWidth = -1;
    VARIANT_BOOL lineVisible = VARIANT_FALSE;
    LONG pointDiameter = -1;
    LONG pointOutlineWidth = -1;
    VARIANT_BOOL pointVisible = VARIANT_FALSE;
    ASSERT_EQ(style->GetLayerDrawingOptions(
                  layerId,
                  &fillColor,
                  &fillTransparency,
                  &fillVisible,
                  &outlineColor,
                  &outlineTransparency,
                  &outlineWidth,
                  &outlineVisible,
                  &lineWidth,
                  &lineVisible,
                  &pointDiameter,
                  &pointOutlineWidth,
                  &pointVisible),
              S_OK);
    EXPECT_EQ(fillColor, RGB(245, 40, 25));
    EXPECT_EQ(fillTransparency, 0);
    EXPECT_EQ(fillVisible, VARIANT_TRUE);
    EXPECT_EQ(outlineColor, RGB(70, 10, 5));
    EXPECT_EQ(outlineTransparency, 64);
    EXPECT_EQ(outlineWidth, 5);
    EXPECT_EQ(outlineVisible, VARIANT_TRUE);
    EXPECT_EQ(lineWidth, 3);
    EXPECT_EQ(lineVisible, VARIANT_TRUE);
    EXPECT_EQ(pointDiameter, 11);
    EXPECT_EQ(pointOutlineWidth, 2);
    EXPECT_EQ(pointVisible, VARIANT_TRUE);

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ExpectLayerFillNear(surface.Get(), 60, 50, _control.Get());

    const auto styleEvents = events.Sink()->LayerEvents();
    ASSERT_EQ(styleEvents.size(), 1U);
    EXPECT_EQ(styleEvents.front().eventId, 9);
    EXPECT_EQ(styleEvents.front().layerId, layerId);

    EXPECT_EQ(style->SetLayerDrawingOptions(
                  layerId,
                  fillColor,
                  fillTransparency,
                  fillVisible,
                  outlineColor,
                  outlineTransparency,
                  outlineWidth,
                  outlineVisible,
                  lineWidth,
                  lineVisible,
                  pointDiameter,
                  pointOutlineWidth,
                  pointVisible),
              S_OK);
    EXPECT_EQ(style->SetLayerDrawingOptions(
                  layerId,
                  fillColor,
                  256,
                  fillVisible,
                  outlineColor,
                  outlineTransparency,
                  outlineWidth,
                  outlineVisible,
                  lineWidth,
                  lineVisible,
                  pointDiameter,
                  pointOutlineWidth,
                  pointVisible),
              E_INVALIDARG);
    EXPECT_EQ(style->SetLayerDrawingOptions(
                  layerId,
                  fillColor,
                  fillTransparency,
                  fillVisible,
                  outlineColor,
                  outlineTransparency,
                  outlineWidth,
                  outlineVisible,
                  lineWidth,
                  lineVisible,
                  0,
                  pointOutlineWidth,
                  pointVisible),
              E_INVALIDARG);
    EXPECT_EQ(style->SetLayerDrawingOptions(
                  layerId + 1,
                  fillColor,
                  fillTransparency,
                  fillVisible,
                  outlineColor,
                  outlineTransparency,
                  outlineWidth,
                  outlineVisible,
                  lineWidth,
                  lineVisible,
                  pointDiameter,
                  pointOutlineWidth,
                  pointVisible),
              E_INVALIDARG);
    EXPECT_EQ(events.Sink()->LayerEvents().size(), 1U);

    OLE_COLOR retainedFill{};
    ASSERT_EQ(style->GetLayerDrawingOptions(
                  layerId,
                  &retainedFill,
                  &fillTransparency,
                  &fillVisible,
                  &outlineColor,
                  &outlineTransparency,
                  &outlineWidth,
                  &outlineVisible,
                  &lineWidth,
                  &lineVisible,
                  &pointDiameter,
                  &pointOutlineWidth,
                  &pointVisible),
              S_OK);
    EXPECT_EQ(retainedFill, fillColor);
}

TEST_F(ActiveXMapTest, TranslatesSystemOleColorsBeforeStoringStyle)
{
    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    ComPtr<IMapWinGISControl7> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    LONGLONG layerId = 0;
    ASSERT_EQ(control->GetLayerId(0, &layerId), S_OK);
    ComPtr<IMapWinGISControlLayerStyle2> style;
    ASSERT_EQ(_control.As(&style), S_OK);

    constexpr OLE_COLOR systemFill = static_cast<OLE_COLOR>(
        0x80000000UL | static_cast<ULONG>(COLOR_WINDOW));
    constexpr OLE_COLOR systemOutline = static_cast<OLE_COLOR>(
        0x80000000UL | static_cast<ULONG>(COLOR_WINDOWTEXT));
    ASSERT_EQ(style->SetLayerDrawingOptions(
                  layerId,
                  systemFill,
                  0,
                  VARIANT_TRUE,
                  systemOutline,
                  0,
                  1,
                  VARIANT_TRUE,
                  1,
                  VARIANT_TRUE,
                  6,
                  1,
                  VARIANT_TRUE),
              S_OK);

    OLE_COLOR fillColor{};
    LONG fillTransparency = 0;
    VARIANT_BOOL fillVisible = VARIANT_FALSE;
    OLE_COLOR outlineColor{};
    LONG outlineTransparency = 0;
    LONG outlineWidth = 0;
    VARIANT_BOOL outlineVisible = VARIANT_FALSE;
    LONG lineWidth = 0;
    VARIANT_BOOL lineVisible = VARIANT_FALSE;
    LONG pointDiameter = 0;
    LONG pointOutlineWidth = 0;
    VARIANT_BOOL pointVisible = VARIANT_FALSE;
    ASSERT_EQ(style->GetLayerDrawingOptions(
                  layerId,
                  &fillColor,
                  &fillTransparency,
                  &fillVisible,
                  &outlineColor,
                  &outlineTransparency,
                  &outlineWidth,
                  &outlineVisible,
                  &lineWidth,
                  &lineVisible,
                  &pointDiameter,
                  &pointOutlineWidth,
                  &pointVisible),
              S_OK);
    EXPECT_EQ(fillColor, ::GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(outlineColor, ::GetSysColor(COLOR_WINDOWTEXT));

    constexpr OLE_COLOR invalidSystemColor =
        static_cast<OLE_COLOR>(0x800000FFUL);
    EXPECT_EQ(style->SetLayerDrawingOptions(
                  layerId,
                  invalidSystemColor,
                  0,
                  VARIANT_TRUE,
                  systemOutline,
                  0,
                  1,
                  VARIANT_TRUE,
                  1,
                  VARIANT_TRUE,
                  6,
                  1,
                  VARIANT_TRUE),
              E_INVALIDARG);
    OLE_COLOR retainedFill{};
    ASSERT_EQ(style->GetLayerDrawingOptions(
                  layerId,
                  &retainedFill,
                  &fillTransparency,
                  &fillVisible,
                  &outlineColor,
                  &outlineTransparency,
                  &outlineWidth,
                  &outlineVisible,
                  &lineWidth,
                  &lineVisible,
                  &pointDiameter,
                  &pointOutlineWidth,
                  &pointVisible),
              S_OK);
    EXPECT_EQ(retainedFill, ::GetSysColor(COLOR_WINDOW));
}

TEST_F(ActiveXMapTest, DeliversReentrantLayerChangesToAllSinksInOrder)
{
    GdalEventSubscription first(_control.Get());
    GdalEventSubscription second(_control.Get());
    ASSERT_EQ(first.Result(), S_OK);
    ASSERT_EQ(second.Result(), S_OK);

    struct RenameOnAdd final
    {
        IMapWinGISControl7* control = nullptr;
        HRESULT result = S_OK;
        bool renamed = false;

        static HRESULT Observe(
            void* const context,
            const DISPID eventId) noexcept
        {
            auto& observation = *static_cast<RenameOnAdd*>(context);
            if (eventId != 3 || observation.renamed)
            {
                return S_OK;
            }
            observation.renamed = true;
            LONGLONG layerId = 0;
            observation.result = observation.control->GetLayerId(0, &layerId);
            if (FAILED(observation.result))
            {
                return observation.result;
            }
            observation.result = observation.control->SetLayerName(
                layerId,
                ATL::CComBSTR(L"Renamed during event"));
            return observation.result;
        }
    };

    ComPtr<IMapWinGISControl7> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    RenameOnAdd observation{control.Get()};
    first.Sink()->SetLayerEventCallback(
        &RenameOnAdd::Observe,
        &observation);

    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    EXPECT_EQ(observation.result, S_OK);
    EXPECT_TRUE(observation.renamed);

    const auto firstEvents = first.Sink()->LayerEvents();
    const auto secondEvents = second.Sink()->LayerEvents();
    ASSERT_EQ(firstEvents.size(), 2U);
    ASSERT_EQ(secondEvents.size(), 2U);
    EXPECT_EQ(firstEvents[0].eventId, 3);
    EXPECT_EQ(firstEvents[1].eventId, 7);
    EXPECT_EQ(secondEvents[0].eventId, 3);
    EXPECT_EQ(secondEvents[1].eventId, 7);
}

TEST_F(ActiveXMapTest, FailedNestedLoadPreservesOuterLayerAddedEvent)
{
    class NestedLoadSink final :
        public Microsoft::WRL::RuntimeClass<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
            IAdviseSink>
    {
    public:
        void STDMETHODCALLTYPE OnDataChange(FORMATETC*, STGMEDIUM*) override {}
        void STDMETHODCALLTYPE OnViewChange(DWORD, LONG) override
        {
            ++changes;
            if (changes == 1)
            {
                nestedResult = control->LoadVectorDataset(nullptr);
            }
        }
        void STDMETHODCALLTYPE OnRename(IMoniker*) override {}
        void STDMETHODCALLTYPE OnSave() override {}
        void STDMETHODCALLTYPE OnClose() override {}

        IMapWinGISControl* control = nullptr;
        HRESULT nestedResult = S_OK;
        int changes = 0;
    };

    GdalEventSubscription events(_control.Get());
    ASSERT_EQ(events.Result(), S_OK);
    const auto sink = Microsoft::WRL::Make<NestedLoadSink>();
    ASSERT_NE(sink, nullptr);
    sink->control = _control.Get();
    ASSERT_EQ(_viewObject->SetAdvise(
        DVASPECT_CONTENT,
        0,
        sink.Get()), S_OK);

    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    EXPECT_EQ(sink->nestedResult, E_INVALIDARG);
    EXPECT_EQ(sink->changes, 1);
    const auto layerEvents = events.Sink()->LayerEvents();
    ASSERT_EQ(layerEvents.size(), 1U);
    EXPECT_EQ(layerEvents[0].eventId, 3);

    ASSERT_EQ(_viewObject->SetAdvise(
        DVASPECT_CONTENT,
        0,
        nullptr), S_OK);
}

TEST_F(ActiveXMapTest, ViewChangeCallbackCanReleaseTheControlDuringLoad)
{
    class ReleaseControlSink final :
        public Microsoft::WRL::RuntimeClass<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
            IAdviseSink>
    {
    public:
        void STDMETHODCALLTYPE OnDataChange(FORMATETC*, STGMEDIUM*) override {}
        void STDMETHODCALLTYPE OnViewChange(DWORD, LONG) override
        {
            auto callback = std::move(onViewChange);
            if (callback)
            {
                callback();
            }
        }
        void STDMETHODCALLTYPE OnRename(IMoniker*) override {}
        void STDMETHODCALLTYPE OnSave() override {}
        void STDMETHODCALLTYPE OnClose() override {}
        std::function<void()> onViewChange;
    };

    const auto sink = Microsoft::WRL::Make<ReleaseControlSink>();
    ASSERT_NE(sink, nullptr);
    ASSERT_EQ(_viewObject->SetAdvise(
        DVASPECT_CONTENT,
        0,
        sink.Get()), S_OK);
    bool released = false;
    sink->onViewChange = [this, &released]
    {
        released = true;
        _control.Reset();
        _window.Reset();
        _viewObject.Reset();
    };
    ASSERT_EQ(LoadRectangles({{0, 0, 1, 1}}), S_OK);
    EXPECT_TRUE(released);
    EXPECT_EQ(_control.Get(), nullptr);
    EXPECT_EQ(_window.Get(), nullptr);
    EXPECT_EQ(_viewObject.Get(), nullptr);
}

TEST_F(ActiveXMapTest, PreservesDispatchIdsAndInterfaceIdentity)
{
    ComPtr<IMapWinGISControl> first;
    ComPtr<IMapWinGISControl2> second;
    ComPtr<IMapWinGISControl3> third;
    ComPtr<IMapWinGISControl4> fourth;
    ComPtr<IMapWinGISControl5> fifth;
    ComPtr<IMapWinGISControl6> sixth;
    ComPtr<IMapWinGISControl7> seventh;
    ComPtr<IMapWinGISControlProjection> projection;
    ComPtr<IMapWinGISControlTiles> tiles;
    ComPtr<IMapWinGISControlTiles2> tiles2;
    ComPtr<IMapWinGISControlLayerStyle> layerStyle;
    ComPtr<IMapWinGISControlLayerStyle2> layerStyle2;
    ASSERT_EQ(_control.As(&first), S_OK);
    ASSERT_EQ(_control.As(&second), S_OK);
    ASSERT_EQ(_control.As(&third), S_OK);
    ASSERT_EQ(_control.As(&fourth), S_OK);
    ASSERT_EQ(_control.As(&fifth), S_OK);
    ASSERT_EQ(_control.As(&sixth), S_OK);
    ASSERT_EQ(_control.As(&seventh), S_OK);
    ASSERT_EQ(_control.As(&projection), S_OK);
    ASSERT_EQ(_control.As(&tiles), S_OK);
    ASSERT_EQ(_control.As(&tiles2), S_OK);
    ASSERT_EQ(_control.As(&layerStyle), S_OK);
    ASSERT_EQ(_control.As(&layerStyle2), S_OK);
    ComPtr<IUnknown> identity;
    ASSERT_EQ(fourth.As(&identity), S_OK);
    ComPtr<IUnknown> other;
    ASSERT_EQ(first.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(second.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(third.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(fifth.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(sixth.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(seventh.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(tiles2.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());
    other.Reset();
    ASSERT_EQ(layerStyle.As(&other), S_OK);
    EXPECT_EQ(identity.Get(), other.Get());

    const IID firstIid{0x1B6D4167, 0xB2D7, 0x4AE4, {0x8F, 0x88, 0x92, 0xC5, 0x75, 0xBF, 0x4A, 0xF7}};
    const IID secondIid{0x2C386A29, 0xC378, 0x45C1, {0xB8, 0xD5, 0x56, 0x24, 0x50, 0x0C, 0xCF, 0xF2}};
    const IID thirdIid{0x994F4526, 0x284B, 0x463F, {0x8E, 0xD5, 0x15, 0x51, 0xB6, 0x01, 0x98, 0x1B}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl), firstIid));
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl2), secondIid));
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl3), thirdIid));
    const IID fifthIid{0x4F8CE31A, 0x60D1, 0x4B9D, {0xA4, 0xAF, 0x2C, 0x80, 0xC5, 0xF6, 0x3A, 0x91}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl5), fifthIid));
    const IID sixthIid{0x3481B2DB, 0x11CE, 0x4563, {0xB0, 0x7E, 0x4C, 0x7B, 0xCE, 0xC7, 0x2C, 0xEB}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl6), sixthIid));
    const IID seventhIid{0x7C3D70B7, 0x0EE5, 0x4E60,
                         {0x9D, 0x2A, 0x68, 0xB8, 0xE3, 0xF2, 0xC1, 0x4A}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControl7), seventhIid));
    const IID projectionIid{0x26717861, 0xE47D, 0x4326,
                            {0x94, 0x14, 0xFC, 0xF2, 0xE9, 0x04, 0xB7, 0x0D}};
    EXPECT_TRUE(IsEqualIID(
        __uuidof(IMapWinGISControlProjection), projectionIid));
    const IID tilesIid{0x269A47AB, 0xAE37, 0x418C,
                       {0xA1, 0x4D, 0x7F, 0xC8, 0xBC, 0x00, 0x15, 0x60}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControlTiles), tilesIid));
    const IID tiles2Iid{0x8B4F46D9, 0xFD52, 0x4C6C,
                        {0xA5, 0xC1, 0x3B, 0x6C, 0x5A, 0x0E, 0x2D, 0x17}};
    EXPECT_TRUE(IsEqualIID(__uuidof(IMapWinGISControlTiles2), tiles2Iid));
    const IID layerStyleIid{
        0xB943AA37, 0x96AF, 0x497C,
        {0xB1, 0xD3, 0xA8, 0xD1, 0xB6, 0xE8, 0xD0, 0xF7}};
    EXPECT_TRUE(IsEqualIID(
        __uuidof(IMapWinGISControlLayerStyle), layerStyleIid));
    const IID layerStyle2Iid{
        0x99C05989, 0x1215, 0x410B,
        {0x8D, 0xEC, 0xDD, 0xB4, 0x93, 0x5B, 0x54, 0xF5}};
    EXPECT_TRUE(IsEqualIID(
        __uuidof(IMapWinGISControlLayerStyle2), layerStyle2Iid));

    ComPtr<IDispatch> dispatch;
    ASSERT_EQ(_control.As(&dispatch), S_OK);
    struct Member { const wchar_t* name; DISPID id; };
    const Member members[]{
        {L"LoadVectorDataset", 2}, {L"FitToMap", 9}, {L"ZoomIn", 10},
        {L"ZoomOut", 11}, {L"Pan", 12}, {L"ZoomAt", 13},
        {L"ZoomToLayer", 14}, {L"LayerCount", 15},
        {L"LoadVectorDatasetEx", 16}, {L"GetLayerId", 17},
        {L"BeginLoadVectorDataset", 18}, {L"CancelLoadVectorDataset", 19},
        {L"EndLoadVectorDataset", 20}, {L"MouseMode", 21},
        {L"RemoveLayer", 22}, {L"MoveLayer", 23},
        {L"GetLayerName", 24}, {L"SetLayerName", 25},
        {L"GetLayerVisible", 26}, {L"SetLayerVisible", 27},
        {L"GetLayerPosition", 28}, {L"GetLayerGeometryType", 29},
        {L"GetLayerFeatureCount", 30}, {L"GetLayerSourcePath", 31},
        {L"GetLayerKind", 32}};
    for (const auto& member : members)
    {
        std::wstring name(member.name);
        LPOLESTR namePointer = name.data();
        DISPID id = DISPID_UNKNOWN;
        ASSERT_EQ(dispatch->GetIDsOfNames(IID_NULL, &namePointer, 1, LOCALE_USER_DEFAULT, &id), S_OK);
        EXPECT_EQ(id, member.id) << name.c_str();
    }

    const std::vector<mwg::Extent> rectangles{{0, 0, 10, 10}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(), "dispatch.gpkg", rectangles);
    ATL::CComVariant argument(path.c_str());
    DISPPARAMS parameters{&argument, nullptr, 1, 0};
    ASSERT_EQ(dispatch->Invoke(2, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD,
        &parameters, nullptr, nullptr, nullptr), S_OK);
    DISPPARAMS noArguments{};
    ATL::CComVariant result;
    ASSERT_EQ(dispatch->Invoke(15, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
        &noArguments, &result, nullptr, nullptr), S_OK);
    EXPECT_EQ(result.vt, VT_I4);
    EXPECT_EQ(result.lVal, 1);
}

TEST_F(ActiveXMapTest, MouseModeDefaultsToPanAndRejectsUnsupportedValues)
{
    ComPtr<IMapWinGISControl6> control;
    ASSERT_EQ(_control.As(&control), S_OK);

    LONG actual = -1;
    ASSERT_EQ(control->get_MouseMode(&actual), S_OK);
    EXPECT_EQ(actual, 0);

    for (const LONG mode : {1L, 2L, 0L})
    {
        ASSERT_EQ(control->put_MouseMode(mode), S_OK) << mode;
        ASSERT_EQ(control->get_MouseMode(&actual), S_OK);
        EXPECT_EQ(actual, mode);
    }

    ASSERT_EQ(control->put_MouseMode(2), S_OK);
    for (const LONG mode : {(std::numeric_limits<LONG>::min)(), -1L, 3L,
                            (std::numeric_limits<LONG>::max)()})
    {
        EXPECT_EQ(control->put_MouseMode(mode), E_INVALIDARG) << mode;
        ASSERT_EQ(control->get_MouseMode(&actual), S_OK);
        EXPECT_EQ(actual, 2) << mode;
    }
}

TEST_F(ActiveXMapTest, MouseModeIsAvailableThroughDefaultDispatch)
{
    ComPtr<IDispatch> dispatch;
    ASSERT_EQ(_control.As(&dispatch), S_OK);
    UINT typeInfoCount = 0;
    ASSERT_EQ(dispatch->GetTypeInfoCount(&typeInfoCount), S_OK);
    ASSERT_EQ(typeInfoCount, 1U);
    ComPtr<ITypeInfo> typeInfo;
    ASSERT_EQ(dispatch->GetTypeInfo(0, LOCALE_USER_DEFAULT, &typeInfo), S_OK);
    TYPEATTR* attributes = nullptr;
    ASSERT_EQ(typeInfo->GetTypeAttr(&attributes), S_OK);
    EXPECT_TRUE(IsEqualIID(attributes->guid, __uuidof(IMapWinGISControl7)));
    typeInfo->ReleaseTypeAttr(attributes);

    std::wstring nameStorage(L"MouseMode");
    LPOLESTR name = nameStorage.data();
    DISPID id = DISPID_UNKNOWN;
    ASSERT_EQ(dispatch->GetIDsOfNames(IID_NULL, &name, 1, LOCALE_USER_DEFAULT, &id), S_OK);
    ASSERT_EQ(id, 21);
    DISPPARAMS noArguments{};
    ATL::CComVariant result;
    ASSERT_EQ(dispatch->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
        &noArguments, &result, nullptr, nullptr), S_OK);
    ASSERT_EQ(result.vt, VT_I4);
    EXPECT_EQ(result.lVal, 0);

    DISPID propertyPut = DISPID_PROPERTYPUT;
    ATL::CComVariant argument(1L);
    DISPPARAMS parameters{&argument, &propertyPut, 1, 1};
    ASSERT_EQ(dispatch->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT,
        &parameters, nullptr, nullptr, nullptr), S_OK);
    result.Clear();
    ASSERT_EQ(dispatch->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
        &noArguments, &result, nullptr, nullptr), S_OK);
    ASSERT_EQ(result.vt, VT_I4);
    EXPECT_EQ(result.lVal, 1);
}


TEST_F(ActiveXMapTest, ExposesClassInfoAndGdalTypeInformation)
{
    ComPtr<IProvideClassInfo2> classInfo;
    ASSERT_EQ(_control.As(&classInfo), S_OK);

    GUID sourceDispId{};
    ASSERT_EQ(
        classInfo->GetGUID(GUIDKIND_DEFAULT_SOURCE_DISP_IID, &sourceDispId),
        S_OK);
    EXPECT_TRUE(IsEqualIID(sourceDispId, __uuidof(IMapWinGISControlEvents)));

    ComPtr<ITypeInfo> coclassInfo;
    ASSERT_EQ(classInfo->GetClassInfo(&coclassInfo), S_OK);
    TYPEATTR* coclassAttributes = nullptr;
    ASSERT_EQ(coclassInfo->GetTypeAttr(&coclassAttributes), S_OK);
    EXPECT_TRUE(IsEqualGUID(coclassAttributes->guid, __uuidof(MapWinGISControl)));
    const UINT interfaceCount = coclassAttributes->cImplTypes;
    coclassInfo->ReleaseTypeAttr(coclassAttributes);
    bool foundDefaultInterface = false;
    for (UINT index = 0; index < interfaceCount; ++index)
    {
        INT flags = 0;
        ASSERT_EQ(coclassInfo->GetImplTypeFlags(index, &flags), S_OK);
        if ((flags & IMPLTYPEFLAG_FDEFAULT) == 0 || (flags & IMPLTYPEFLAG_FSOURCE) != 0)
        {
            continue;
        }
        HREFTYPE reference{};
        ASSERT_EQ(coclassInfo->GetRefTypeOfImplType(index, &reference), S_OK);
        ComPtr<ITypeInfo> defaultInfo;
        ASSERT_EQ(coclassInfo->GetRefTypeInfo(reference, &defaultInfo), S_OK);
        TYPEATTR* defaultAttributes = nullptr;
        ASSERT_EQ(defaultInfo->GetTypeAttr(&defaultAttributes), S_OK);
        EXPECT_TRUE(IsEqualIID(defaultAttributes->guid, __uuidof(IMapWinGISControl7)));
        defaultInfo->ReleaseTypeAttr(defaultAttributes);
        foundDefaultInterface = true;
    }
    EXPECT_TRUE(foundDefaultInterface);

    ComPtr<IMapWinGISControlGdal> gdal;
    ASSERT_EQ(_control.As(&gdal), S_OK);
    UINT typeInfoCount = 0;
    ASSERT_EQ(gdal->GetTypeInfoCount(&typeInfoCount), S_OK);
    EXPECT_EQ(typeInfoCount, 1U);
    ComPtr<ITypeInfo> gdalTypeInfo;
    ASSERT_EQ(gdal->GetTypeInfo(0, LOCALE_USER_DEFAULT, &gdalTypeInfo), S_OK);
    TYPEATTR* gdalAttributes = nullptr;
    ASSERT_EQ(gdalTypeInfo->GetTypeAttr(&gdalAttributes), S_OK);
    EXPECT_TRUE(IsEqualIID(gdalAttributes->guid, __uuidof(IMapWinGISControlGdal)));
    gdalTypeInfo->ReleaseTypeAttr(gdalAttributes);
}

TEST_F(ActiveXMapTest, PersistsRenderingPreferenceThroughStream)
{
    ComPtr<IPersistStreamInit> persistence;
    ASSERT_EQ(_control.As(&persistence), S_OK);
    ComPtr<IMapWinGISControl2> control;
    ASSERT_EQ(_control.As(&control), S_OK);

    ATL::CComBSTR openGl(L"OpenGL");
    ASSERT_EQ(control->put_RenderingBackendPreference(openGl), S_OK);
    EXPECT_EQ(persistence->IsDirty(), S_OK);

    ComPtr<IStream> stream;
    ASSERT_EQ(CreateStreamOnHGlobal(nullptr, TRUE, &stream), S_OK);
    ASSERT_EQ(persistence->Save(stream.Get(), TRUE), S_OK);
    EXPECT_EQ(persistence->IsDirty(), S_FALSE);
    ASSERT_EQ(control->put_RenderingBackendPreference(openGl), S_OK);
    EXPECT_EQ(persistence->IsDirty(), S_FALSE);

    using GetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    const auto getClassObject = reinterpret_cast<GetClassObject>(
        GetProcAddress(_module->Get(), "DllGetClassObject"));
    ASSERT_NE(getClassObject, nullptr);
    ComPtr<IClassFactory> factory;
    ASSERT_EQ(getClassObject(
        __uuidof(MapWinGISControl), IID_PPV_ARGS(&factory)), S_OK);
    ComPtr<IMapWinGISControl2> restoredControl;
    ASSERT_EQ(factory->CreateInstance(
        nullptr, IID_PPV_ARGS(&restoredControl)), S_OK);
    ComPtr<IPersistStreamInit> restoredPersistence;
    ASSERT_EQ(restoredControl.As(&restoredPersistence), S_OK);

    LARGE_INTEGER beginning{};
    ASSERT_EQ(stream->Seek(beginning, STREAM_SEEK_SET, nullptr), S_OK);
    ASSERT_EQ(restoredPersistence->Load(stream.Get()), S_OK);
    EXPECT_EQ(restoredPersistence->IsDirty(), S_FALSE);

    ATL::CComBSTR actual;
    ASSERT_EQ(restoredControl->get_RenderingBackendPreference(&actual), S_OK);
    EXPECT_STREQ(actual, L"OpenGL");
}

TEST_F(ActiveXMapTest, LoadsLegacyEmptyPropertyStream)
{
    ComPtr<IPersistStreamInit> persistence;
    ASSERT_EQ(_control.As(&persistence), S_OK);
    ComPtr<IStream> stream;
    ASSERT_EQ(CreateStreamOnHGlobal(nullptr, TRUE, &stream), S_OK);
    const DWORD version = _ATL_VER;
    ASSERT_EQ(stream->Write(&version, sizeof(version), nullptr), S_OK);
    LARGE_INTEGER beginning{};
    ASSERT_EQ(stream->Seek(beginning, STREAM_SEEK_SET, nullptr), S_OK);
    ASSERT_EQ(persistence->Load(stream.Get()), S_OK);
    EXPECT_EQ(persistence->IsDirty(), S_FALSE);
}

TEST_F(ActiveXMapTest, RejectsNewerLegacyStreamVersion)
{
    ComPtr<IPersistStreamInit> persistence;
    ASSERT_EQ(_control.As(&persistence), S_OK);
    ComPtr<IStream> stream;
    ASSERT_EQ(CreateStreamOnHGlobal(nullptr, TRUE, &stream), S_OK);
    const DWORD version = _ATL_VER + 1;
    ASSERT_EQ(stream->Write(&version, sizeof(version), nullptr), S_OK);
    LARGE_INTEGER beginning{};
    ASSERT_EQ(stream->Seek(beginning, STREAM_SEEK_SET, nullptr), S_OK);
    EXPECT_TRUE(FAILED(persistence->Load(stream.Get())));
}


TEST_F(ActiveXMapTest, PersistsRenderingPreferenceThroughPropertyBag)
{
    ComPtr<IPersistPropertyBag> persistence;
    ASSERT_EQ(_control.As(&persistence), S_OK);
    ComPtr<IMapWinGISControl2> control;
    ASSERT_EQ(_control.As(&control), S_OK);

    ATL::CComBSTR openGl(L"OpenGL");
    ASSERT_EQ(control->put_RenderingBackendPreference(openGl), S_OK);

    ATL::CComObject<TestPropertyBag>* rawBag = nullptr;
    ASSERT_EQ(ATL::CComObject<TestPropertyBag>::CreateInstance(&rawBag), S_OK);
    ASSERT_NE(rawBag, nullptr);
    rawBag->AddRef();
    ComPtr<IPropertyBag> bag;
    bag.Attach(rawBag);
    ASSERT_EQ(persistence->Save(bag.Get(), TRUE, FALSE), S_OK);

    using GetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    const auto getClassObject = reinterpret_cast<GetClassObject>(
        GetProcAddress(_module->Get(), "DllGetClassObject"));
    ASSERT_NE(getClassObject, nullptr);
    ComPtr<IClassFactory> factory;
    ASSERT_EQ(getClassObject(__uuidof(MapWinGISControl), IID_PPV_ARGS(&factory)), S_OK);
    ComPtr<IMapWinGISControl2> restoredControl;
    ASSERT_EQ(factory->CreateInstance(nullptr, IID_PPV_ARGS(&restoredControl)), S_OK);
    ComPtr<IPersistPropertyBag> restoredPersistence;
    ASSERT_EQ(restoredControl.As(&restoredPersistence), S_OK);
    ASSERT_EQ(restoredPersistence->Load(bag.Get(), nullptr), S_OK);

    ATL::CComBSTR actual;
    ASSERT_EQ(restoredControl->get_RenderingBackendPreference(&actual), S_OK);
    EXPECT_STREQ(actual, L"OpenGL");
}

TEST(ActiveXModule, ParsesDllInstallRegistrationScope)
{
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(nullptr),
        DllInstallRegistrationScope::Machine);
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(L""),
        DllInstallRegistrationScope::Machine);
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(L"user"),
        DllInstallRegistrationScope::User);
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(L"USER"),
        DllInstallRegistrationScope::User);
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(L"machine"),
        DllInstallRegistrationScope::Invalid);
    EXPECT_EQ(
        ParseDllInstallRegistrationScope(L"user "),
        DllInstallRegistrationScope::Invalid);
}

TEST_F(ActiveXMapTest, ExtendedLoadRefitsAnExistingNavigationView)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    const std::vector<mwg::Extent> rectangles{{0, 0, 10, 10}};
    const auto path = mwg::test::MakeRectanglesDataset(
        _directory.Path(), "refit.gpkg", rectangles);
    ComPtr<IMapWinGISControl4> control;
    ASSERT_EQ(_control.As(&control), S_OK);
    LONGLONG id = 0;
    ASSERT_EQ(control->LoadVectorDatasetEx(ATL::CComBSTR(path.c_str()), &id), S_OK);
    BitmapSurface initial(120, 100);
    BitmapSurface zoomed(120, 100);
    BitmapSurface refitted(120, 100);
    ASSERT_TRUE(initial.IsValid());
    ASSERT_TRUE(zoomed.IsValid());
    ASSERT_TRUE(refitted.IsValid());
    ASSERT_EQ(Draw(initial.Get(), 120, 100), S_OK);
    ASSERT_EQ(control->ZoomIn(2), S_OK);
    ASSERT_EQ(Draw(zoomed.Get(), 120, 100), S_OK);
    ASSERT_TRUE(HasDifferentPixel(initial.Get(), zoomed.Get(), 120, 100));
    ASSERT_EQ(control->LoadVectorDatasetEx(ATL::CComBSTR(path.c_str()), &id), S_OK);
    ASSERT_EQ(Draw(refitted.Get(), 120, 100), S_OK);
    mwg::Viewport expected(120, 100);
    ASSERT_TRUE(expected.FitExtent({0, 0, 10, 10}, 12.0));
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    const mwg::Viewport actual =
        Access::Viewport(Access::Control(_control.Get()));
    ASSERT_TRUE(actual.Resolution().has_value());
    ASSERT_TRUE(actual.Center().has_value());
    ASSERT_TRUE(expected.Resolution().has_value());
    ASSERT_TRUE(expected.Center().has_value());
    EXPECT_DOUBLE_EQ(actual.Resolution().value(), expected.Resolution().value());
    EXPECT_DOUBLE_EQ(actual.Center()->x, expected.Center()->x);
    EXPECT_DOUBLE_EQ(actual.Center()->y, expected.Center()->y);
    ExpectLayerFillNear(refitted.Get(), 60, 50, _control.Get());
}

TEST_F(ActiveXMapTest, RejectedLoadsLeaveTheMapAndRenderingUnchanged)
{
    const ATL::CComBSTR missingPath(
        (_directory.Path() / "missing.geojson").c_str());
    EXPECT_EQ(_control->LoadVectorDataset(missingPath), E_FAIL);
    VARIANT_BOOL loaded = VARIANT_TRUE;
    ASSERT_EQ(_control->get_LayerLoaded(&loaded), S_OK);
    EXPECT_EQ(loaded, VARIANT_FALSE);
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface before(120, 100);
    BitmapSurface after(120, 100);
    ASSERT_TRUE(before.IsValid());
    ASSERT_TRUE(after.IsValid());
    ASSERT_EQ(Draw(before.Get(), 120, 100), S_OK);
    EXPECT_EQ(_control->LoadVectorDataset(missingPath), E_FAIL);
    LONGLONG count = -1;
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 1);
    ASSERT_EQ(Draw(after.Get(), 120, 100), S_OK);
    for (int y = 0; y < 100; ++y)
    {
        for (int x = 0; x < 120; ++x)
        {
            ASSERT_EQ(GetPixel(before.Get(), x, y), GetPixel(after.Get(), x, y)) << x << ", " << y;
        }
    }
}

TEST_F(ActiveXMapTest, LoadsAndDrawsPolylineLayers)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadLine(), S_OK);

    VARIANT_BOOL loaded = VARIANT_FALSE;
    ASSERT_EQ(_control->get_LayerLoaded(&loaded), S_OK);
    EXPECT_EQ(loaded, VARIANT_TRUE);
    LONGLONG count = -1;
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 1);

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);

    std::size_t linePixels = 0;
    for (int y = 0; y < 100; ++y)
    {
        for (int x = 0; x < 120; ++x)
        {
            linePixels += GetPixel(surface.Get(), x, y) == RGB(24, 58, 82);
        }
    }
    EXPECT_GT(linePixels, 0U);
}

TEST_F(ActiveXMapTest, LoadsAndDrawsPointLayers)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadPoint(), S_OK);
    ASSERT_EQ(LoadMultiPoint(), S_OK);

    VARIANT_BOOL loaded = VARIANT_FALSE;
    ASSERT_EQ(_control->get_LayerLoaded(&loaded), S_OK);
    EXPECT_EQ(loaded, VARIANT_TRUE);
    LONGLONG count = -1;
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 2);

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);

    std::size_t pointPixels = 0;
    for (int y = 0; y < 100; ++y)
    {
        for (int x = 0; x < 120; ++x)
        {
            pointPixels += GetPixel(surface.Get(), x, y) == RGB(61, 122, 169);
        }
    }
    EXPECT_GT(pointPixels, 0U);
}

TEST_F(ActiveXMapTest, LoadsLayersWhenTheDriverCannotReportAFeatureCount)
{
    _readDriver = std::make_unique<mwg::test::VectorReadTestDriver>();
    _readDriver->unknownCount = true;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(_control->LoadVectorDataset(
        ATL::CComBSTR(mwg::test::VectorReadTestDriver::kPath)), S_OK);

    LONGLONG count = -1;
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 3);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ExpectLayerFillNear(surface.Get(), 60, 50, _control.Get());
}

TEST_F(ActiveXMapTest, ValidatedLoadsDoNotRereadGeometryOnTheFirstDraw)
{
    _readDriver = std::make_unique<mwg::test::VectorReadTestDriver>();
    ASSERT_EQ(Resize(120, 100), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    for (int load = 1; load <= 2; ++load)
    {
        ASSERT_EQ(_control->LoadVectorDataset(
            ATL::CComBSTR(mwg::test::VectorReadTestDriver::kPath)), S_OK);
        ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
        EXPECT_EQ(_readDriver->readCalls, 4 * load);
        ExpectLayerFillNear(surface.Get(), 60, 50, _control.Get());
    }

    _readDriver->failOnSecondRead = true;
    EXPECT_EQ(_control->LoadVectorDataset(
        ATL::CComBSTR(mwg::test::VectorReadTestDriver::kPath)), E_FAIL);
    LONGLONG count = -1;
    ASSERT_EQ(_control->get_FeatureCount(&count), S_OK);
    EXPECT_EQ(count, 6);
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_EQ(_readDriver->readCalls, 10);
    ExpectLayerFillNear(surface.Get(), 60, 50, _control.Get());
}

TEST_F(ActiveXMapTest, AlternateDrawBoundsDoNotChangeTheLiveSizeUsedForFitting)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 24, 18), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    mwg::Viewport expected(120, 100);
    ASSERT_TRUE(expected.FitExtent({0, 0, 10, 5}, 12.0));
    const auto sample = mwg::ToPixel(*expected.MapToScreen({1, 2.5}));
    ASSERT_TRUE(sample.has_value());
    ExpectLayerFillNear(
        surface.Get(), sample->x, sample->y, _control.Get());
    ASSERT_EQ(Resize(200, 120), S_OK);
    BitmapSurface resized(200, 120);
    ASSERT_TRUE(resized.IsValid());
    ASSERT_EQ(Draw(resized.Get(), 200, 120), S_OK);
    expected.SetSize(200, 120);
    const auto moved = mwg::ToPixel(*expected.MapToScreen({1, 2.5}));
    ASSERT_TRUE(moved.has_value());
    ExpectLayerFillNear(
        resized.Get(), moved->x, moved->y, _control.Get());
}

TEST_F(ActiveXMapTest, AlternateSizeDrawsScaleTheLiveVisibleExtent)
{
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    mwg::Viewport live(120, 100);
    ASSERT_TRUE(live.FitExtent({0, 0, 10, 5}, 12.0));
    mwg::Viewport printed(240, 200);
    ASSERT_TRUE(printed.FitExtent(live.VisibleExtent()));

    BitmapSurface surface(240, 200);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 240, 200), S_OK);

    // At the screen resolution the rectangle would cover only the middle of
    // a double-size target, leaving its right part unpainted.
    for (const mwg::MapPoint point : {mwg::MapPoint{0.5, 2.5}, mwg::MapPoint{9.5, 2.5}})
    {
        const auto pixel = mwg::ToPixel(*printed.MapToScreen(point));
        ASSERT_TRUE(pixel.has_value());
        ExpectLayerFillNear(
            surface.Get(), pixel->x, pixel->y, _control.Get());
    }
    const auto outside = mwg::ToPixel(*printed.MapToScreen({-0.5, 2.5}));
    ASSERT_TRUE(outside.has_value());
    EXPECT_EQ(GetPixel(surface.Get(), outside->x, outside->y), GetSysColor(COLOR_WINDOW));

    // The live view keeps its size and scale.
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    EXPECT_DOUBLE_EQ(Access::Resolution(Access::Control(_control.Get())), *live.Resolution());
}

TEST_F(ActiveXMapTest, ScaledDrawsKeepScreenBuffersAtTheClientSize)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    LoadRectanglesWithFillMeshes({{0, 0, 10, 5}});
    ASSERT_EQ(_control->put_RenderingBackendPreference(ATL::CComBSTR(L"OpenGL")), S_OK);
    BitmapSurface surface(480, 401);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    if (backend == nullptr || std::wcscmp(backend, L"OpenGL") != 0)
    {
        GTEST_SKIP() << "The control selected GDI for the OpenGL preference.";
    }
    const auto& control = Access::Control(_control.Get());
    const auto frameDc = Access::Frame(control).Get();
    const auto cacheDc = Access::LayerCache(control).Get();
    const auto capacity = Access::StagingCapacity(control);
    ASSERT_GT(capacity, 0U);
    ASSERT_TRUE(Access::CacheValid(control));
    ASSERT_EQ(Draw(surface.Get(), 480, 401), S_OK);
    EXPECT_EQ(Access::Frame(control).Width(), 120);
    EXPECT_EQ(Access::Frame(control).Height(), 100);
    EXPECT_EQ(Access::Frame(control).Get(), frameDc);
    EXPECT_EQ(Access::LayerCache(control).Width(), 120);
    EXPECT_EQ(Access::LayerCache(control).Height(), 100);
    EXPECT_EQ(Access::LayerCache(control).Get(), cacheDc);
    EXPECT_EQ(Access::StagingCapacity(control), capacity);
    EXPECT_TRUE(Access::CacheValid(control));
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_EQ(Access::Frame(control).Get(), frameDc);
    EXPECT_EQ(Access::StagingCapacity(control), capacity);
}

TEST_F(ActiveXMapTest, ClearLayersReleasesLazyFillMeshes)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    ASSERT_EQ(_control->put_RenderingBackendPreference(ATL::CComBSTR(L"OpenGL")), S_OK);

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    if (backend == nullptr || std::wcscmp(backend, L"OpenGL") != 0)
    {
        GTEST_SKIP() << "The control selected GDI for the OpenGL preference.";
    }

    const auto& control = Access::Control(_control.Get());
    EXPECT_GT(Access::FillMeshCacheSize(control), 0U);
    ASSERT_EQ(_control->ClearLayers(), S_OK);
    EXPECT_EQ(Access::FillMeshCacheSize(control), 0U);
}

TEST_F(ActiveXMapTest, ReactivatingTheControlRestartsFillMeshPreparation)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(
            ATL::CComBSTR(L"Automatic")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    CMapWinGISControl& control = Access::Control(_control.Get());
    ASSERT_TRUE(Access::FillMeshPreparationDispatchCreated(control));

    LRESULT result = 0;
    ASSERT_TRUE(SUCCEEDED(
        _window->OnWindowMessage(WM_DESTROY, 0, 0, &result)));
    EXPECT_FALSE(Access::FillMeshPreparationDispatchCreated(control));

    ASSERT_TRUE(SUCCEEDED(
        _window->OnWindowMessage(WM_CREATE, 0, 0, &result)));
    EXPECT_TRUE(Access::FillMeshPreparationDispatchCreated(control));
    EXPECT_EQ(Access::FillMeshCacheSize(control), 1U);
}

TEST_F(ActiveXMapTest, FillMeshCompletionBeforeTheFirstPaintWaitsForThatFrame)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(
            ATL::CComBSTR(L"Automatic")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    CMapWinGISControl& control = Access::Control(_control.Get());
    ASSERT_TRUE(Access::WaitForCompletedFillMeshPreparation(control));

    // The posted completion outranks the pending WM_PAINT; it must not
    // publish meshes or warm OpenGL before the first frame is presented.
    Access::DeliverFillMeshCompletion(control);
    EXPECT_TRUE(Access::FillMeshPublicationDeferred(control));
    EXPECT_TRUE(Access::HasCompletedFillMeshPreparation(control));

    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    ATL::CComBSTR backend;
    ASSERT_EQ(_control->get_RenderingBackend(&backend), S_OK);
    EXPECT_STREQ(backend, L"GDI");
    EXPECT_FALSE(Access::FillMeshPublicationDeferred(control));

    Access::DeliverFillMeshCompletion(control);
    EXPECT_FALSE(Access::FillMeshPublicationDeferred(control));
    EXPECT_FALSE(Access::HasCompletedFillMeshPreparation(control));
}

TEST_F(ActiveXMapTest, AnUndrawableFrameKeepsFillMeshPublicationDeferred)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(
        _control->put_RenderingBackendPreference(
            ATL::CComBSTR(L"Automatic")),
        S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    CMapWinGISControl& control = Access::Control(_control.Get());
    ASSERT_TRUE(Access::WaitForCompletedFillMeshPreparation(control));
    Access::DeliverFillMeshCompletion(control);
    ASSERT_TRUE(Access::FillMeshPublicationDeferred(control));

    ASSERT_EQ(Resize(0, 0), S_OK);
    BitmapSurface surface(1, 1);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 0, 0), S_OK);
    EXPECT_TRUE(Access::FillMeshPublicationDeferred(control));
    EXPECT_TRUE(Access::HasCompletedFillMeshPreparation(control));
}

TEST_F(ActiveXMapTest, DragDrawBlitsWholePixelShiftsAndRendersFractionalOrHugeShifts)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    auto& control = Access::Control(_control.Get());
    const auto initial = Access::CachedCenter(control);
    ASSERT_TRUE(Access::PanDuringDrag(control, 4.0));
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_DOUBLE_EQ(Access::CachedCenter(control).x, initial.x);
    ASSERT_TRUE(Access::PanDuringDrag(control, 0.25));
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_NE(Access::CachedCenter(control).x, initial.x);
    const auto fractional = Access::CachedCenter(control);
    ASSERT_TRUE(Access::PanDuringDrag(control, 120.0));
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_NE(Access::CachedCenter(control).x, fractional.x);
    ASSERT_TRUE(Access::PanDuringDrag(control, 1e12));
    // The finite offscreen polygon is clipped before GDI integer conversion,
    // so the resulting frame remains valid for pan caching.
    EXPECT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    EXPECT_TRUE(Access::CacheValid(control));
}

TEST_F(ActiveXMapTest, FailedResizeInvalidatesTheCacheAndNotifiesTheHost)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    class ViewChangeSink final :
        public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IAdviseSink>
    {
    public:
        void STDMETHODCALLTYPE OnDataChange(FORMATETC*, STGMEDIUM*) override {}
        void STDMETHODCALLTYPE OnViewChange(DWORD, LONG) override { ++changes; }
        void STDMETHODCALLTYPE OnRename(IMoniker*) override {}
        void STDMETHODCALLTYPE OnSave() override {}
        void STDMETHODCALLTYPE OnClose() override {}
        int changes = 0;
    };

    ASSERT_EQ(Resize(120, 100), S_OK);
    ASSERT_EQ(LoadRectangles({{0, 0, 10, 5}}), S_OK);
    BitmapSurface surface(120, 100);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_EQ(Draw(surface.Get(), 120, 100), S_OK);
    auto& control = Access::Control(_control.Get());
    ASSERT_TRUE(Access::CacheValid(control));
    _readDriver = std::make_unique<mwg::test::VectorReadTestDriver>();
    Access::StagePendingFit(control, mwg::VectorDataset::Open(mwg::test::VectorReadTestDriver::kPath));
    _readDriver->failExtent = true;
    const auto sink = Microsoft::WRL::Make<ViewChangeSink>();
    ASSERT_NE(sink, nullptr);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, sink.Get()), S_OK);
    const mwg::GdalEnvironment::QuietScope quiet;
    ASSERT_EQ(Resize(200, 120), S_OK);
    EXPECT_GT(_readDriver->extentCalls, 0);
    EXPECT_FALSE(Access::CacheValid(control));
    EXPECT_EQ(sink->changes, 1);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, nullptr), S_OK);
}

TEST_F(ActiveXMapTest, MouseZoomCancellationNotifiesOnlyWhenARepaintIsNeeded)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    class ViewChangeSink final :
        public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IAdviseSink>
    {
    public:
        void STDMETHODCALLTYPE OnDataChange(FORMATETC*, STGMEDIUM*) override {}
        void STDMETHODCALLTYPE OnViewChange(DWORD, LONG) override { ++changes; }
        void STDMETHODCALLTYPE OnRename(IMoniker*) override {}
        void STDMETHODCALLTYPE OnSave() override {}
        void STDMETHODCALLTYPE OnClose() override {}
        int changes = 0;
    };

    ASSERT_EQ(Resize(320, 240), S_OK);
    const auto sink = Microsoft::WRL::Make<ViewChangeSink>();
    ASSERT_NE(sink, nullptr);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, sink.Get()), S_OK);

    CMapWinGISControl& nativeControl = Access::Control(_control.Get());
    Access::StageMouseZoom(nativeControl, POINT{40, 30}, POINT{120, 90});
    LRESULT inputResult = 0;
    ASSERT_EQ(
        _window->OnWindowMessage(WM_CAPTURECHANGED, 0, 0, &inputResult),
        S_OK);
    EXPECT_FALSE(Access::IsMouseZooming(nativeControl));
    EXPECT_EQ(sink->changes, 1);

    Access::StageMouseZoom(nativeControl, POINT{40, 30}, POINT{120, 90});
    ASSERT_EQ(
        _window->OnWindowMessage(
            WM_SIZE,
            0,
            MAKELPARAM(320, 240),
            &inputResult),
        S_OK);
    EXPECT_FALSE(Access::IsMouseZooming(nativeControl));
    EXPECT_EQ(sink->changes, 2);

    Access::StageMouseZoom(nativeControl, POINT{40, 30}, POINT{120, 90});
    ComPtr<IOleObject> oleObject;
    ASSERT_EQ(_control.As(&oleObject), S_OK);
    ASSERT_EQ(oleObject->Close(OLECLOSE_NOSAVE), S_OK);
    EXPECT_FALSE(Access::IsMouseZooming(nativeControl));
    EXPECT_EQ(sink->changes, 2);
    ASSERT_EQ(_viewObject->SetAdvise(DVASPECT_CONTENT, 0, nullptr), S_OK);
}

TEST_F(ActiveXMapTest, MouseZoomOverlayUsesTranslucentFillAndTwoPixelBlueBorder)
{
    using Access = mwg::activex::testing::MapWinGISControlTestAccess;
    constexpr int width = 100;
    constexpr int height = 80;
    constexpr COLORREF kBorderColor = RGB(0, 120, 215);
    constexpr COLORREF kFillColor = RGB(173, 216, 230);
    constexpr BYTE kBorderOpacity = 230;
    constexpr BYTE kFillOpacity = 38;

    ASSERT_EQ(Resize(width, height), S_OK);
    BitmapSurface surface(width, height);
    ASSERT_TRUE(surface.IsValid());

    const COLORREF background = GetSysColor(COLOR_WINDOW);
    const auto assertBlendedPixel = [&](const int x,
                                        const int y,
                                        const COLORREF source,
                                        const BYTE opacity)
    {
        const COLORREF actual = GetPixel(surface.Get(), x, y);
        EXPECT_NE(actual, CLR_INVALID);
        const auto expectedChannel = [opacity](const BYTE backgroundChannel,
                                               const BYTE sourceChannel)
        {
            return static_cast<BYTE>((
                static_cast<unsigned int>(backgroundChannel) * (255u - opacity) +
                static_cast<unsigned int>(sourceChannel) * opacity + 127u) / 255u);
        };
        const COLORREF expected = RGB(
            expectedChannel(GetRValue(background), GetRValue(source)),
            expectedChannel(GetGValue(background), GetGValue(source)),
            expectedChannel(GetBValue(background), GetBValue(source)));
        EXPECT_NEAR(GetRValue(actual), GetRValue(expected), 1);
        EXPECT_NEAR(GetGValue(actual), GetGValue(expected), 1);
        EXPECT_NEAR(GetBValue(actual), GetBValue(expected), 1);
    };

    CMapWinGISControl& nativeControl = Access::Control(_control.Get());
    Access::StageMouseZoom(nativeControl, POINT{78, 64}, POINT{20, 16});
    ASSERT_EQ(Draw(surface.Get(), width, height), S_OK);

    assertBlendedPixel(40, 40, kFillColor, kFillOpacity);
    assertBlendedPixel(22, 40, kFillColor, kFillOpacity);
    assertBlendedPixel(75, 40, kFillColor, kFillOpacity);
    assertBlendedPixel(40, 18, kFillColor, kFillOpacity);
    assertBlendedPixel(40, 61, kFillColor, kFillOpacity);
    assertBlendedPixel(20, 40, kBorderColor, kBorderOpacity);
    assertBlendedPixel(21, 40, kBorderColor, kBorderOpacity);
    assertBlendedPixel(76, 40, kBorderColor, kBorderOpacity);
    assertBlendedPixel(77, 40, kBorderColor, kBorderOpacity);
    assertBlendedPixel(40, 16, kBorderColor, kBorderOpacity);
    assertBlendedPixel(40, 17, kBorderColor, kBorderOpacity);
    assertBlendedPixel(40, 62, kBorderColor, kBorderOpacity);
    assertBlendedPixel(40, 63, kBorderColor, kBorderOpacity);
    EXPECT_EQ(GetPixel(surface.Get(), 19, 40), background);
    EXPECT_EQ(GetPixel(surface.Get(), 78, 40), background);

    Access::ClearMouseZoom(nativeControl);
    ASSERT_FALSE(Access::IsMouseZooming(nativeControl));
    ASSERT_EQ(Draw(surface.Get(), width, height), S_OK);
    EXPECT_EQ(GetPixel(surface.Get(), 20, 40), background);
    EXPECT_EQ(GetPixel(surface.Get(), 40, 40), background);

    Access::StageMouseZoom(nativeControl, POINT{50, 40}, POINT{47, 37});
    ASSERT_EQ(Draw(surface.Get(), width, height), S_OK);
    for (int y = 37; y < 40; ++y)
    {
        for (int x = 47; x < 50; ++x)
        {
            assertBlendedPixel(x, y, kBorderColor, kBorderOpacity);
        }
    }
    EXPECT_EQ(GetPixel(surface.Get(), 46, 37), background);
}

TEST(ActiveXActivation, CreatesControlThroughClassFactory)
{
    ComApartment apartment;
    ASSERT_TRUE(SUCCEEDED(apartment.Result()))
        << "CoInitializeEx failed with HRESULT "
        << std::hex << static_cast<unsigned long>(apartment.Result());

    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
    ASSERT_NE(pathLength, 0u);
    ASSERT_LT(pathLength, static_cast<DWORD>(MAX_PATH));

    const std::filesystem::path controlPath =
        std::filesystem::path(executablePath).parent_path() / L"MapWinGIS.ocx";
    Module module(LoadLibraryW(controlPath.c_str()));
    ASSERT_NE(module.Get(), nullptr)
        << "LoadLibrary failed with error " << GetLastError();

    using GetClassObjectFunction = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    const auto getClassObject = reinterpret_cast<GetClassObjectFunction>(
        GetProcAddress(module.Get(), "DllGetClassObject"));
    ASSERT_NE(getClassObject, nullptr);

    CLSID classId{};
    ASSERT_EQ(CLSIDFromString(
                  L"{2F0AB6FC-F7C0-4E42-A002-A61F9C6F294F}",
                  &classId),
              S_OK);

    ComPtr<IClassFactory> classFactory;
    HRESULT result = getClassObject(
        classId,
        IID_IClassFactory,
        reinterpret_cast<void**>(classFactory.GetAddressOf()));
    ASSERT_TRUE(SUCCEEDED(result))
        << "DllGetClassObject failed with HRESULT "
        << std::hex << static_cast<unsigned long>(result);

    ComPtr<IUnknown> control;
    result = classFactory->CreateInstance(
        nullptr,
        IID_IUnknown,
        reinterpret_cast<void**>(control.GetAddressOf()));
    ASSERT_TRUE(SUCCEEDED(result))
        << "IClassFactory::CreateInstance failed with HRESULT "
        << std::hex << static_cast<unsigned long>(result);

    ComPtr<IPersist> persist;
    result = control.As(&persist);
    ASSERT_TRUE(SUCCEEDED(result));

    CLSID persistedClassId{};
    result = persist->GetClassID(&persistedClassId);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_TRUE(IsEqualCLSID(persistedClassId, classId));

    ComPtr<IViewObjectEx> viewObject;
    result = control.As(&viewObject);
    ASSERT_TRUE(SUCCEEDED(result));

    DWORD viewStatus{};
    result = viewObject->GetViewStatus(&viewStatus);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_EQ(
        viewStatus & (VIEWSTATUS_SOLIDBKGND | VIEWSTATUS_OPAQUE),
        static_cast<DWORD>(VIEWSTATUS_SOLIDBKGND | VIEWSTATUS_OPAQUE));

    BitmapSurface surface(80, 60);
    ASSERT_TRUE(surface.IsValid());
    ASSERT_TRUE(PatBlt(surface.Get(), 0, 0, 80, 60, BLACKNESS));

    RECTL drawBounds{0, 0, 24, 18};
    result = viewObject->Draw(
        DVASPECT_CONTENT,
        -1,
        nullptr,
        nullptr,
        nullptr,
        surface.Get(),
        &drawBounds,
        nullptr,
        nullptr,
        0);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_EQ(GetPixel(surface.Get(), 23, 17), GetSysColor(COLOR_WINDOW));
    EXPECT_EQ(GetPixel(surface.Get(), 24, 18), RGB(0, 0, 0));

    drawBounds = {0, 0, 80, 60};
    result = viewObject->Draw(
        DVASPECT_CONTENT,
        -1,
        nullptr,
        nullptr,
        nullptr,
        surface.Get(),
        &drawBounds,
        nullptr,
        nullptr,
        0);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_EQ(GetPixel(surface.Get(), 79, 59), GetSysColor(COLOR_WINDOW));

    ComPtr<IMapWinGISControl> originalInterface;
    result = control.As(&originalInterface);
    ASSERT_TRUE(SUCCEEDED(result));

    ComPtr<IMapWinGISControl2> activeXControl;
    result = control.As(&activeXControl);
    ASSERT_TRUE(SUCCEEDED(result));

    VARIANT_BOOL initialized = VARIANT_FALSE;
    result = originalInterface->get_CoreInitialized(&initialized);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_EQ(initialized == VARIANT_TRUE, mwg::GdalEnvironment::IsInitialized());

    BSTR backendPreference{};
    result = activeXControl->get_RenderingBackendPreference(&backendPreference);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_STREQ(backendPreference, L"Automatic");
    SysFreeString(backendPreference);

    backendPreference = SysAllocString(L"SoftwareOnly");
    ASSERT_NE(backendPreference, nullptr);
    EXPECT_EQ(
        activeXControl->put_RenderingBackendPreference(backendPreference),
        E_INVALIDARG);
    SysFreeString(backendPreference);

    backendPreference = SysAllocString(L"gdi");
    ASSERT_NE(backendPreference, nullptr);
    result = activeXControl->put_RenderingBackendPreference(backendPreference);
    SysFreeString(backendPreference);
    ASSERT_TRUE(SUCCEEDED(result));
    result = activeXControl->get_RenderingBackendPreference(&backendPreference);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_STREQ(backendPreference, L"GDI");
    SysFreeString(backendPreference);

    BSTR renderingBackend{};
    result = activeXControl->get_RenderingBackend(&renderingBackend);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_STREQ(renderingBackend, L"Not rendered");
    SysFreeString(renderingBackend);

    BSTR renderingStatus{};
    result = activeXControl->get_RenderingStatus(&renderingStatus);
    ASSERT_TRUE(SUCCEEDED(result));
    EXPECT_STREQ(renderingStatus, L"Rendering has not been attempted.");
    SysFreeString(renderingStatus);
}

TEST(ActiveXHosting, ResizesRepaintsAndRecreatesControl)
{
    if (GetEnvironmentVariableW(L"MWG_TEST_ACTIVEX_HOST", nullptr, 0) == 0)
    {
        GTEST_SKIP() << "Run Verify-ActiveXActivation.ps1 to test registered hosting.";
    }

    ComApartment apartment;
    ASSERT_TRUE(SUCCEEDED(apartment.Result()))
        << "CoInitializeEx failed with HRESULT "
        << std::hex << static_cast<unsigned long>(apartment.Result());
    ASSERT_TRUE(AtlAxWinInit());

    bool openGlUnavailable = false;
    for (int iteration = 0; iteration < 2; ++iteration)
    {
        TestHostWindow hostWindow;
        ASSERT_NE(hostWindow.Get(), nullptr)
            << "CreateWindowExW failed with error " << GetLastError();

        ShowWindow(hostWindow.Get(), SW_SHOW);
        UpdateWindow(hostWindow.Get());

        ATL::CComPtr<IUnknown> host;
        ATL::CComPtr<IUnknown> control;
        const HRESULT result = AtlAxCreateControlEx(
            L"MapWinGIS6.Control.6",
            hostWindow.Get(),
            nullptr,
            &host,
            &control,
            IID_NULL,
            nullptr);
        ASSERT_TRUE(SUCCEEDED(result))
            << "AtlAxCreateControlEx failed with HRESULT "
            << std::hex << static_cast<unsigned long>(result);

        ATL::CComPtr<IUnknown> hostedControl;
        const HRESULT queryResult = AtlAxGetControl(hostWindow.Get(), &hostedControl);
        ASSERT_TRUE(SUCCEEDED(queryResult));
        ASSERT_NE(hostedControl.p, nullptr);

        ATL::CComQIPtr<IOleObject> oleObject(hostedControl);
        ASSERT_NE(oleObject.p, nullptr);
        ATL::CComPtr<IOleClientSite> clientSite;
        ASSERT_TRUE(SUCCEEDED(oleObject->GetClientSite(&clientSite)));
        ATL::CComQIPtr<IOleInPlaceSite> inPlaceSite(clientSite);
        ASSERT_NE(inPlaceSite.p, nullptr);

        RECT hostBounds{};
        ASSERT_TRUE(GetClientRect(hostWindow.Get(), &hostBounds));
        const HRESULT activateResult = oleObject->DoVerb(
            OLEIVERB_INPLACEACTIVATE,
            nullptr,
            clientSite,
            0,
            hostWindow.Get(),
            &hostBounds);
        ASSERT_TRUE(SUCCEEDED(activateResult));

        if (iteration == 0)
        {
            RegisterHostedTestAlgorithms();
            ATL::CComQIPtr<IMapWinGISControlGdal> gdalControl(hostedControl);
            ASSERT_NE(gdalControl.p, nullptr);
            ATL::CComQIPtr<IConnectionPointContainer> connectionPoints(hostedControl);
            ASSERT_NE(connectionPoints.p, nullptr);
            ATL::CComPtr<IConnectionPoint> connectionPoint;
            ASSERT_TRUE(SUCCEEDED(connectionPoints->FindConnectionPoint(
                __uuidof(IMapWinGISControlEvents),
                &connectionPoint)));

            ComPtr<GdalEventSink> eventSink;
            eventSink.Attach(new GdalEventSink());
            DWORD adviseCookie = 0;
            const HRESULT adviseResult = connectionPoint->Advise(
                eventSink.Get(),
                &adviseCookie);
            ASSERT_TRUE(SUCCEEDED(adviseResult));

            struct ConnectionPointSubscription final
            {
                ATL::CComPtr<IConnectionPoint> connectionPoint;
                DWORD cookie = 0;

                ~ConnectionPointSubscription()
                {
                    if (connectionPoint != nullptr && cookie != 0)
                    {
                        connectionPoint->Unadvise(cookie);
                    }
                }
            } subscription{connectionPoint, adviseCookie};

            mwg::test::TempDirectory operationDirectory;
            const std::filesystem::path input =
                mwg::test::MakeRaster(operationDirectory.Path(), "gdal-source.tif");
            const std::filesystem::path output =
                operationDirectory.Path() / "gdal-converted.png";
            std::vector<std::wstring> argumentTexts{
                L"--input",
                input.wstring(),
                L"--output",
                output.wstring(),
                L"--output-format",
                L"PNG"};
            using SafeArrayPtr =
                std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)>;
            SafeArrayPtr arguments(
                SafeArrayCreateVector(
                    VT_BSTR,
                    0,
                    static_cast<ULONG>(argumentTexts.size())),
                &SafeArrayDestroy);
            ASSERT_NE(arguments, nullptr);
            for (std::size_t index = 0; index < argumentTexts.size(); ++index)
            {
                using BstrPtr = std::unique_ptr<wchar_t, decltype(&SysFreeString)>;
                BstrPtr argument(
                    SysAllocStringLen(
                        argumentTexts[index].data(),
                        static_cast<UINT>(argumentTexts[index].size())),
                    &SysFreeString);
                ASSERT_NE(argument, nullptr);
                LONG arrayIndex = static_cast<LONG>(index);
                const HRESULT setResult = SafeArrayPutElement(
                    arguments.get(),
                    &arrayIndex,
                    argument.get());
                ASSERT_TRUE(SUCCEEDED(setResult));
            }

            using BstrPtr = std::unique_ptr<wchar_t, decltype(&SysFreeString)>;
            BstrPtr algorithmPath(SysAllocString(L"raster convert"), &SysFreeString);
            ASSERT_NE(algorithmPath, nullptr);
            LONGLONG operationId = 0;
            const HRESULT beginResult = gdalControl->BeginGdalOperation(
                algorithmPath.get(),
                arguments.get(),
                &operationId);
            ASSERT_TRUE(SUCCEEDED(beginResult))
                << "BeginGdalOperation failed with HRESULT "
                << std::hex << static_cast<unsigned long>(beginResult);
            ASSERT_GT(operationId, 0);

            ASSERT_TRUE(PumpUntilGdalCompletion(
                *eventSink.Get(),
                operationId,
                std::chrono::steady_clock::now() + std::chrono::seconds(10)));
            EXPECT_TRUE(eventSink->WasDeliveredOn(std::this_thread::get_id()));

            VARIANT_BOOL succeeded = VARIANT_FALSE;
            VARIANT_BOOL cancelled = VARIANT_FALSE;
            LONG errorCode = 0;
            LONG callbackErrorCode = 0;
            BSTR rawCallbackError = nullptr;
            BSTR rawSummary = nullptr;
            BSTR rawDiagnostics = nullptr;
            SAFEARRAY* rawWarnings = nullptr;
            const HRESULT endResult = gdalControl->EndGdalOperation(
                operationId,
                &succeeded,
                &cancelled,
                &errorCode,
                &callbackErrorCode,
                &rawCallbackError,
                &rawSummary,
                &rawDiagnostics,
                &rawWarnings);
            BstrPtr summary(rawSummary, &SysFreeString);
            BstrPtr diagnostics(rawDiagnostics, &SysFreeString);
            BstrPtr callbackError(rawCallbackError, &SysFreeString);
            SafeArrayPtr warnings(rawWarnings, &SafeArrayDestroy);
            ASSERT_TRUE(SUCCEEDED(endResult));
            EXPECT_EQ(succeeded, VARIANT_TRUE) << diagnostics.get();
            EXPECT_EQ(cancelled, VARIANT_FALSE);
            EXPECT_EQ(callbackErrorCode, 0);

            using DatasetPtr =
                std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
            DatasetPtr converted(
                static_cast<GDALDataset*>(GDALOpen(
                    ToUtf8(output).c_str(),
                    GA_ReadOnly)),
                &GDALClose);
            ASSERT_NE(converted, nullptr);
            std::uint8_t pixel = 0;
            ASSERT_EQ(
                converted->GetRasterBand(1)->RasterIO(
                    GF_Read,
                    0,
                    0,
                    1,
                    1,
                    &pixel,
                    1,
                    1,
                    GDT_Byte,
                    0,
                    0),
                CE_None);
            EXPECT_EQ(pixel, 42);

            const auto finishOperation = [&](const LONGLONG id,
                                             ComGdalResult& operationResult)
            {
                if (!PumpUntilGdalCompletion(
                        *eventSink.Get(),
                        id,
                        std::chrono::steady_clock::now() +
                            std::chrono::seconds(10)))
                {
                    return E_ABORT;
                }
                return EndGdalOperation(
                    gdalControl,
                    id,
                    operationResult);
            };

            ComCancellation cancellation{
                gdalControl,
                0,
                E_FAIL,
                E_FAIL};
            eventSink->SetProgressCallback(
                &ComCancellation::Cancel,
                &cancellation);
            LONGLONG cancelledOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex progress",
                {},
                &cancelledOperationId)));
            cancellation.operationId = cancelledOperationId;
            ComGdalResult cancelledResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                cancelledOperationId,
                cancelledResult)));
            EXPECT_EQ(cancellation.first, S_OK);
            EXPECT_EQ(cancellation.repeated, S_FALSE);
            EXPECT_EQ(cancelledResult.succeeded, VARIANT_FALSE);
            EXPECT_EQ(cancelledResult.cancelled, VARIANT_TRUE);

            eventSink->SetProgressCallback(&FailProgress, nullptr);
            LONGLONG callbackFailureOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex progress",
                {},
                &callbackFailureOperationId)));
            ComGdalResult callbackFailureResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                callbackFailureOperationId,
                callbackFailureResult)));
            EXPECT_EQ(callbackFailureResult.succeeded, VARIANT_TRUE);
            EXPECT_EQ(
                callbackFailureResult.callbackErrorCode,
                static_cast<LONG>(E_FAIL));
            EXPECT_FALSE(callbackFailureResult.callbackError.empty());

            eventSink->SetProgressCallback(nullptr, nullptr);
            ComPtr<GdalEventSink> endSink;
            endSink.Attach(new GdalEventSink());
            DWORD endSinkCookie = 0;
            ASSERT_TRUE(SUCCEEDED(connectionPoint->Advise(
                endSink.Get(),
                &endSinkCookie)));
            ComEndAttempt endAttempt{gdalControl};
            eventSink->SetCompletionCallback(&FailCompletion, nullptr);
            endSink->SetCompletionCallback(&ComEndAttempt::TryEnd, &endAttempt);
            LONGLONG callbackEndOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex diagnostics",
                {},
                &callbackEndOperationId)));
            ComGdalResult callbackEndResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                callbackEndOperationId,
                callbackEndResult)));
            EXPECT_EQ(endAttempt.result, E_PENDING);
            EXPECT_EQ(
                callbackEndResult.callbackErrorCode,
                static_cast<LONG>(E_FAIL));
            EXPECT_FALSE(callbackEndResult.callbackError.empty());
            eventSink->SetCompletionCallback(nullptr, nullptr);
            endSink->SetCompletionCallback(nullptr, nullptr);
            EXPECT_TRUE(SUCCEEDED(connectionPoint->Unadvise(endSinkCookie)));

            LONGLONG warningOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex diagnostics",
                {},
                &warningOperationId)));
            ComGdalResult warningResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                warningOperationId,
                warningResult)));
            EXPECT_EQ(warningResult.succeeded, VARIANT_TRUE);
            ASSERT_EQ(warningResult.warnings.size(), 1u);
            EXPECT_NE(
                warningResult.warnings.front().find(L"COM test warning"),
                std::wstring::npos);

            NestedDispatchBarrier nestedBarrier;
            struct NestedDispatchCleanup final
            {
                GdalEventSink& eventSink;
                ~NestedDispatchCleanup()
                {
                    eventSink.SetProgressCallback(nullptr, nullptr);
                    nestedDispatchBarrier.store(
                        nullptr,
                        std::memory_order_release);
                }
            } nestedDispatchCleanup{*eventSink.Get()};
            static_cast<void>(nestedDispatchCleanup);
            nestedDispatchBarrier.store(
                &nestedBarrier,
                std::memory_order_release);
            eventSink->SetProgressCallback(
                &PumpNestedMessages,
                &nestedBarrier);
            LONGLONG nestedPumpOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex nested-progress",
                {},
                &nestedPumpOperationId)));
            nestedBarrier.MarkStarted();
            ATL::CComQIPtr<IMapWinGISControl3> mapControl(hostedControl);
            ASSERT_NE(mapControl.p, nullptr);
            const HWND dispatchWindow =
                mwg::activex::testing::MapWinGISControlTestAccess::DispatchWindowHandle(
                    mwg::activex::testing::MapWinGISControlTestAccess::Control(
                        mapControl.p));
            ASSERT_NE(dispatchWindow, nullptr);
            ASSERT_TRUE(::KillTimer(
                dispatchWindow,
                mwg::activex::kGdalDispatchRetryTimerId));
            ComGdalResult nestedPumpResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                nestedPumpOperationId,
                nestedPumpResult)));
            EXPECT_EQ(nestedPumpResult.succeeded, VARIANT_TRUE);
            EXPECT_EQ(nestedPumpResult.callbackErrorCode, 0);
            EXPECT_EQ(
                eventSink->ProgressCount(nestedPumpOperationId),
                2u);
            EXPECT_EQ(nestedBarrier.NestedDispatchCount(), 1);

            LONGLONG failureOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex diagnostics",
                {L"--fail"},
                &failureOperationId)));
            ComGdalResult failureResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                failureOperationId,
                failureResult)));
            EXPECT_EQ(failureResult.succeeded, VARIANT_FALSE);
            EXPECT_FALSE(failureResult.diagnostics.empty());

            LONGLONG unknownOperationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-unknown algorithm",
                {},
                &unknownOperationId)));
            ComGdalResult unknownResult;
            ASSERT_TRUE(SUCCEEDED(finishOperation(
                unknownOperationId,
                unknownResult)));
            EXPECT_EQ(unknownResult.succeeded, VARIANT_FALSE);
            EXPECT_NE(
                unknownResult.diagnostics.find(L"Unknown GDAL algorithm"),
                std::wstring::npos);

            EXPECT_TRUE(SUCCEEDED(connectionPoint->Unadvise(adviseCookie)));
        }

        ComPtr<IViewObjectEx> viewObject;
        const HRESULT viewResult = hostedControl->QueryInterface(
            IID_PPV_ARGS(viewObject.GetAddressOf()));
        ASSERT_TRUE(SUCCEEDED(viewResult));

        ATL::CComPtr<IOleInPlaceFrame> inPlaceFrame;
        ATL::CComPtr<IOleInPlaceUIWindow> documentWindow;
        OLEINPLACEFRAMEINFO frameInfo{};
        frameInfo.cb = sizeof(frameInfo);
        RECT initialBounds{};
        RECT initialClip{};
        ASSERT_TRUE(SUCCEEDED(inPlaceSite->GetWindowContext(
            &inPlaceFrame,
            &documentWindow,
            &initialBounds,
            &initialClip,
            &frameInfo)));

        UpdateWindow(hostWindow.Get());
        ASSERT_TRUE(SetWindowPos(
            hostWindow.Get(),
            nullptr,
            0,
            0,
            360,
            260,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW));

        RECT resizedBounds{};
        RECT resizedClip{};
        inPlaceFrame = nullptr;
        documentWindow = nullptr;
        ASSERT_TRUE(SUCCEEDED(inPlaceSite->GetWindowContext(
            &inPlaceFrame,
            &documentWindow,
            &resizedBounds,
            &resizedClip,
            &frameInfo)));
        EXPECT_GT(resizedBounds.right - resizedBounds.left,
                  initialBounds.right - initialBounds.left);
        EXPECT_GT(resizedBounds.bottom - resizedBounds.top,
                  initialBounds.bottom - initialBounds.top);

        RECT invalidatedBounds{};
        EXPECT_TRUE(GetUpdateRect(hostWindow.Get(), &invalidatedBounds, FALSE));

        UpdateWindow(hostWindow.Get());
        EXPECT_FALSE(GetUpdateRect(hostWindow.Get(), nullptr, FALSE));

        const int resizedWidth = resizedBounds.right - resizedBounds.left;
        const int resizedHeight = resizedBounds.bottom - resizedBounds.top;
        BitmapSurface resizedSurface(resizedWidth, resizedHeight);
        ASSERT_TRUE(resizedSurface.IsValid());
        ASSERT_TRUE(PatBlt(
            resizedSurface.Get(),
            0,
            0,
            resizedWidth,
            resizedHeight,
            BLACKNESS));

        const RECTL drawBounds{0, 0, resizedWidth, resizedHeight};
        const HRESULT drawResult = viewObject->Draw(
            DVASPECT_CONTENT,
            -1,
            nullptr,
            nullptr,
            nullptr,
            resizedSurface.Get(),
            &drawBounds,
            nullptr,
            nullptr,
            0);
        ASSERT_TRUE(SUCCEEDED(drawResult));
        EXPECT_EQ(
            GetPixel(resizedSurface.Get(), resizedWidth - 1, resizedHeight - 1),
            GetSysColor(COLOR_WINDOW));

        if (iteration == 0)
        {
            ATL::CComQIPtr<IMapWinGISControl3> rendererControl(hostedControl);
            ASSERT_NE(rendererControl.p, nullptr);
            CMapWinGISControl& nativeControl =
                mwg::activex::testing::MapWinGISControlTestAccess::Control(rendererControl.p);
            mwg::test::TempDirectory renderDirectory;
            const std::vector<mwg::Extent> renderRectangles{{0, 0, 10, 5}};
            const std::filesystem::path renderDataset =
                mwg::test::MakeRectanglesDataset(
                    renderDirectory.Path(),
                    "registered-render.gpkg",
                    renderRectangles);
            const std::wstring renderDatasetText = renderDataset.wstring();
            ATL::CComBSTR renderDatasetBstr(renderDatasetText.c_str());
            ASSERT_EQ(rendererControl->LoadVectorDataset(renderDatasetBstr), S_OK);

            const RECT rendererRect{0, 0, resizedWidth, resizedHeight};
            const RECTL rendererBounds{0, 0, resizedWidth, resizedHeight};
            ATL::CComBSTR gdiPreference(L"GDI");
            ASSERT_EQ(
                rendererControl->put_RenderingBackendPreference(gdiPreference),
                S_OK);
            ASSERT_NE(FillRect(
                resizedSurface.Get(),
                &rendererRect,
                GetSysColorBrush(COLOR_WINDOW)), 0);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                resizedSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            ATL::CComBSTR gdiBackend;
            ASSERT_TRUE(SUCCEEDED(rendererControl->get_RenderingBackend(&gdiBackend)));
            EXPECT_STREQ(gdiBackend, L"GDI");
            ExpectLayerFillNear(
                resizedSurface.Get(),
                resizedWidth / 2,
                resizedHeight / 2,
                hostedControl.p);

            ATL::CComQIPtr<IOleInPlaceObjectWindowless> inputControl(hostedControl);
            ASSERT_NE(inputControl.p, nullptr);
            ATL::CComQIPtr<IMapWinGISControl4> navigationControl(hostedControl);
            ASSERT_NE(navigationControl.p, nullptr);
            ATL::CComQIPtr<IMapWinGISControl6> interactionControl(hostedControl);
            ASSERT_NE(interactionControl.p, nullptr);
            LRESULT inputResult = 0;
            const auto clickAt = [&inputControl, &inputResult](const POINT point)
            {
                const HRESULT buttonDown =
                    inputControl->OnWindowMessage(
                        WM_LBUTTONDOWN,
                        MK_LBUTTON,
                        MAKELPARAM(point.x, point.y),
                        &inputResult);
                if (buttonDown != S_OK)
                {
                    return buttonDown;
                }
                return inputControl->OnWindowMessage(
                    WM_LBUTTONUP,
                    0,
                    MAKELPARAM(point.x, point.y),
                    &inputResult);
            };
            BitmapSurface initialNavigationSurface(resizedWidth, resizedHeight);
            BitmapSurface wheelNavigationSurface(resizedWidth, resizedHeight);
            BitmapSurface panNavigationSurface(resizedWidth, resizedHeight);
            BitmapSurface expectedNavigationSurface(resizedWidth, resizedHeight);
            BitmapSurface rectangleZoomSurface(resizedWidth, resizedHeight);
            BitmapSurface expectedRectangleZoomSurface(resizedWidth, resizedHeight);
            BitmapSurface selectionOverlaySurface(resizedWidth, resizedHeight);
            ASSERT_TRUE(initialNavigationSurface.IsValid());
            ASSERT_TRUE(wheelNavigationSurface.IsValid());
            ASSERT_TRUE(panNavigationSurface.IsValid());
            ASSERT_TRUE(expectedNavigationSurface.IsValid());
            ASSERT_TRUE(rectangleZoomSurface.IsValid());
            ASSERT_TRUE(expectedRectangleZoomSurface.IsValid());
            ASSERT_TRUE(selectionOverlaySurface.IsValid());
            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                initialNavigationSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));

            const int anchorX = resizedWidth / 3;
            const int anchorY = resizedHeight / 3;
            POINT wheelPoint{
                resizedBounds.left + anchorX,
                resizedBounds.top + anchorY};
            ASSERT_TRUE(ClientToScreen(hostWindow.Get(), &wheelPoint));
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEWHEEL,
                    MAKEWPARAM(0, WHEEL_DELTA),
                    MAKELPARAM(wheelPoint.x, wheelPoint.y),
                    &inputResult),
                S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                wheelNavigationSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_TRUE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                wheelNavigationSurface.Get(),
                resizedWidth,
                resizedHeight));

            HWND controlWindow = nullptr;
            const HRESULT getWindowResult = inputControl->GetWindow(&controlWindow);
            POINT dragStart{anchorX, anchorY};
            if (getWindowResult == E_FAIL)
            {
                dragStart.x += resizedBounds.left;
                dragStart.y += resizedBounds.top;
            }
            else
            {
                ASSERT_TRUE(SUCCEEDED(getWindowResult));
                ASSERT_NE(controlWindow, nullptr);
            }

            constexpr int dragDeltaX = 24;
            constexpr int dragDeltaY = 12;
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON,
                    MAKELPARAM(dragStart.x, dragStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON,
                    MAKELPARAM(
                        dragStart.x + dragDeltaX,
                        dragStart.y + dragDeltaY),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONUP,
                    0,
                    MAKELPARAM(
                        dragStart.x + dragDeltaX,
                        dragStart.y + dragDeltaY),
                    &inputResult),
                S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                panNavigationSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_TRUE(HasDifferentPixel(
                wheelNavigationSurface.Get(),
                panNavigationSurface.Get(),
                resizedWidth,
                resizedHeight));

            mwg::Viewport expectedNavigation(resizedWidth, resizedHeight);
            ASSERT_TRUE(expectedNavigation.FitExtent({0, 0, 10, 5}, 12.0));
            ASSERT_TRUE(expectedNavigation.ZoomAt(
                {static_cast<double>(anchorX), static_cast<double>(anchorY)},
                1.2));
            const std::optional<double> resolutionAfterWheel =
                expectedNavigation.Resolution();
            ASSERT_TRUE(resolutionAfterWheel.has_value());
            ASSERT_TRUE(expectedNavigation.Pan(
                -dragDeltaX * *resolutionAfterWheel,
                dragDeltaY * *resolutionAfterWheel));
            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_EQ(
                navigationControl->ZoomAt(anchorX, anchorY, 1.2),
                S_OK);
            ASSERT_EQ(
                navigationControl->Pan(
                    -dragDeltaX * *resolutionAfterWheel,
                    dragDeltaY * *resolutionAfterWheel),
                S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                expectedNavigationSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                panNavigationSurface.Get(),
                expectedNavigationSurface.Get(),
                resizedWidth,
                resizedHeight));
            const auto expectedFeaturePixel =
                mwg::ToPixel(*expectedNavigation.MapToScreen({1, 2.5}));
            ASSERT_TRUE(expectedFeaturePixel.has_value());
            ExpectLayerFillNear(
                panNavigationSurface.Get(),
                expectedFeaturePixel->x,
                expectedFeaturePixel->y,
                hostedControl.p);

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            const mwg::ScreenPoint zoomInScreenPoint{
                static_cast<double>(anchorX),
                static_cast<double>(anchorY)};
            const mwg::Viewport beforeZoomIn =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            const auto zoomInMapPoint = beforeZoomIn.ScreenToMap(zoomInScreenPoint);
            ASSERT_TRUE(zoomInMapPoint.has_value());
            const auto resolutionBeforeZoomIn = beforeZoomIn.Resolution();
            ASSERT_TRUE(resolutionBeforeZoomIn.has_value());
            ASSERT_EQ(interactionControl->put_MouseMode(1), S_OK);
            ASSERT_EQ(clickAt(dragStart), S_OK);

            const mwg::Viewport afterZoomIn =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            const auto zoomInCenter = afterZoomIn.Center();
            const auto resolutionAfterZoomIn = afterZoomIn.Resolution();
            ASSERT_TRUE(zoomInCenter.has_value());
            ASSERT_TRUE(resolutionAfterZoomIn.has_value());
            EXPECT_NEAR(zoomInCenter->x, zoomInMapPoint->x, 1.0e-10);
            EXPECT_NEAR(zoomInCenter->y, zoomInMapPoint->y, 1.0e-10);
            EXPECT_NEAR(
                *resolutionAfterZoomIn,
                *resolutionBeforeZoomIn / mwg::MapView::kDefaultZoomFactor,
                1.0e-12);

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            constexpr int zoomOutOffsetX = 36;
            constexpr int zoomOutOffsetY = 20;
            const mwg::ScreenPoint zoomOutScreenPoint{
                static_cast<double>(anchorX + zoomOutOffsetX),
                static_cast<double>(anchorY + zoomOutOffsetY)};
            const mwg::Viewport beforeZoomOut =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            const auto zoomOutMapPoint = beforeZoomOut.ScreenToMap(zoomOutScreenPoint);
            ASSERT_TRUE(zoomOutMapPoint.has_value());
            const auto resolutionBeforeZoomOut = beforeZoomOut.Resolution();
            ASSERT_TRUE(resolutionBeforeZoomOut.has_value());
            ASSERT_EQ(interactionControl->put_MouseMode(2), S_OK);
            ASSERT_EQ(clickAt(POINT{
                dragStart.x + zoomOutOffsetX,
                dragStart.y + zoomOutOffsetY}), S_OK);

            const mwg::Viewport afterZoomOut =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            const auto zoomOutMapPointAfter = afterZoomOut.ScreenToMap(zoomOutScreenPoint);
            const auto resolutionAfterZoomOut = afterZoomOut.Resolution();
            ASSERT_TRUE(zoomOutMapPointAfter.has_value());
            ASSERT_TRUE(resolutionAfterZoomOut.has_value());
            EXPECT_NEAR(zoomOutMapPointAfter->x, zoomOutMapPoint->x, 1.0e-10);
            EXPECT_NEAR(zoomOutMapPointAfter->y, zoomOutMapPoint->y, 1.0e-10);
            EXPECT_NEAR(
                *resolutionAfterZoomOut,
                *resolutionBeforeZoomOut * mwg::MapView::kDefaultZoomFactor,
                1.0e-12);
            ASSERT_EQ(interactionControl->put_MouseMode(0), S_OK);

            constexpr int selectionHalfWidth = 24;
            constexpr int selectionHalfHeight = 12;
            const int selectionLeft = anchorX - selectionHalfWidth;
            const int selectionTop = anchorY - selectionHalfHeight;
            const int selectionRight = anchorX + selectionHalfWidth;
            const int selectionBottom = anchorY + selectionHalfHeight;
            const double rectangleZoomFactor = std::min(
                static_cast<double>(resizedWidth) /
                    (selectionRight - selectionLeft),
                static_cast<double>(resizedHeight) /
                    (selectionBottom - selectionTop));
            mwg::Viewport expectedRectangleZoom(resizedWidth, resizedHeight);
            const auto expectRectangleZoomView = [&]()
            {
                const mwg::Viewport actualViewport =
                    mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                        nativeControl);
                const auto actualCenter = actualViewport.Center();
                const auto expectedCenter = expectedRectangleZoom.Center();
                ASSERT_TRUE(actualCenter.has_value());
                ASSERT_TRUE(expectedCenter.has_value());
                EXPECT_NEAR(actualCenter->x, expectedCenter->x, 1.0e-10);
                EXPECT_NEAR(actualCenter->y, expectedCenter->y, 1.0e-10);
                const auto actualResolution = actualViewport.Resolution();
                const auto expectedResolution = expectedRectangleZoom.Resolution();
                ASSERT_TRUE(actualResolution.has_value());
                ASSERT_TRUE(expectedResolution.has_value());
                EXPECT_NEAR(*actualResolution, *expectedResolution, 1.0e-12);
            };
            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            const mwg::Viewport selectionViewport =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            const auto selectionTopLeftMap = selectionViewport.ScreenToMap(
                {static_cast<double>(selectionLeft),
                 static_cast<double>(selectionTop)});
            const auto selectionBottomRightMap = selectionViewport.ScreenToMap(
                {static_cast<double>(selectionRight),
                 static_cast<double>(selectionBottom)});
            ASSERT_TRUE(selectionTopLeftMap.has_value());
            ASSERT_TRUE(selectionBottomRightMap.has_value());
            const mwg::Extent selectionExtent{
                std::min(selectionTopLeftMap->x, selectionBottomRightMap->x),
                std::min(selectionTopLeftMap->y, selectionBottomRightMap->y),
                std::max(selectionTopLeftMap->x, selectionBottomRightMap->x),
                std::max(selectionTopLeftMap->y, selectionBottomRightMap->y)};
            const auto selectionResolution = selectionViewport.Resolution();
            ASSERT_TRUE(selectionResolution.has_value());
            expectedRectangleZoom.SetView(
                {selectionExtent.CenterX(), selectionExtent.CenterY()},
                *selectionResolution / rectangleZoomFactor);
            const auto expectSelectionToBeCenteredAndVisible = [&]()
            {
                const mwg::Viewport actualViewport =
                    mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                        nativeControl);
                const auto selectionCenter = actualViewport.MapToScreen(
                    {selectionExtent.CenterX(), selectionExtent.CenterY()});
                ASSERT_TRUE(selectionCenter.has_value());
                EXPECT_NEAR(selectionCenter->x, resizedWidth / 2.0, 1.0);
                EXPECT_NEAR(selectionCenter->y, resizedHeight / 2.0, 1.0);

                const mwg::Extent visibleExtent = actualViewport.VisibleExtent();
                const auto actualResolution = actualViewport.Resolution();
                ASSERT_TRUE(actualResolution.has_value());
                const double containmentTolerance = *actualResolution * 1.0e-6;
                EXPECT_LE(visibleExtent.xMin - containmentTolerance,
                          selectionExtent.xMin);
                EXPECT_GE(visibleExtent.xMax + containmentTolerance,
                          selectionExtent.xMax);
                EXPECT_LE(visibleExtent.yMin - containmentTolerance,
                          selectionExtent.yMin);
                EXPECT_GE(visibleExtent.yMax + containmentTolerance,
                          selectionExtent.yMax);
            };
            const POINT selectionStart{
                dragStart.x - selectionHalfWidth,
                dragStart.y - selectionHalfHeight};
            const POINT selectionEnd{
                dragStart.x + selectionHalfWidth,
                dragStart.y + selectionHalfHeight};
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            EXPECT_TRUE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                selectionOverlaySurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_TRUE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                selectionOverlaySurface.Get(),
                resizedWidth,
                resizedHeight));
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONUP,
                    0,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            EXPECT_FALSE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_EQ(
                navigationControl->ZoomAt(
                    anchorX,
                    anchorY,
                    rectangleZoomFactor),
                S_OK);
            const auto zoomedCenter =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl).Center();
            ASSERT_TRUE(zoomedCenter.has_value());
            ASSERT_EQ(
                navigationControl->Pan(
                    selectionExtent.CenterX() - zoomedCenter->x,
                    selectionExtent.CenterY() - zoomedCenter->y),
                S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                expectedRectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                rectangleZoomSurface.Get(),
                expectedRectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));
            expectRectangleZoomView();
            expectSelectionToBeCenteredAndVisible();

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONUP,
                    0,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                rectangleZoomSurface.Get(),
                expectedRectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));
            expectRectangleZoomView();
            expectSelectionToBeCenteredAndVisible();

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            const POINT tinyStart{dragStart.x, dragStart.y};
            const POINT tinyEnd{dragStart.x + 2, dragStart.y + 2};
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(tinyStart.x, tinyStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(tinyEnd.x, tinyEnd.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONUP,
                    0,
                    MAKELPARAM(tinyEnd.x, tinyEnd.y),
                    &inputResult),
                S_OK);
            EXPECT_FALSE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                rectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    0,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            EXPECT_FALSE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                rectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));

            ASSERT_EQ(navigationControl->FitToMap(), S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_CAPTURECHANGED,
                    0,
                    0,
                    &inputResult),
                S_OK);
            EXPECT_FALSE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                rectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));
            const mwg::Viewport viewportBeforeRepeatedObjectRects =
                mwg::activex::testing::MapWinGISControlTestAccess::Viewport(
                    nativeControl);
            RECT sameSizePosition{
                0,
                0,
                viewportBeforeRepeatedObjectRects.Width(),
                viewportBeforeRepeatedObjectRects.Height()};
            const RECT sameSizeClip = sameSizePosition;
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_LBUTTONDOWN,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionStart.x, selectionStart.y),
                    &inputResult),
                S_OK);
            ASSERT_EQ(
                inputControl->OnWindowMessage(
                    WM_MOUSEMOVE,
                    MK_LBUTTON | MK_SHIFT,
                    MAKELPARAM(selectionEnd.x, selectionEnd.y),
                    &inputResult),
                S_OK);
            EXPECT_TRUE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_EQ(
                inputControl->SetObjectRects(&sameSizePosition, &sameSizeClip),
                S_OK);
            EXPECT_FALSE(
                mwg::activex::testing::MapWinGISControlTestAccess::IsMouseZooming(
                    nativeControl));
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                rectangleZoomSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            EXPECT_FALSE(HasDifferentPixel(
                initialNavigationSurface.Get(),
                rectangleZoomSurface.Get(),
                resizedWidth,
                resizedHeight));
            ASSERT_EQ(navigationControl->FitToMap(), S_OK);

            ATL::CComBSTR openGlPreference(L"OpenGL");
            ASSERT_EQ(
                rendererControl->put_RenderingBackendPreference(openGlPreference),
                S_OK);
            ASSERT_NE(FillRect(
                resizedSurface.Get(),
                &rendererRect,
                GetSysColorBrush(COLOR_WINDOW)), 0);
            ASSERT_TRUE(SUCCEEDED(viewObject->Draw(
                DVASPECT_CONTENT,
                -1,
                nullptr,
                nullptr,
                nullptr,
                resizedSurface.Get(),
                &rendererBounds,
                nullptr,
                nullptr,
                0)));
            ATL::CComBSTR openGlBackend;
            ASSERT_TRUE(SUCCEEDED(
                rendererControl->get_RenderingBackend(&openGlBackend)));
            if (openGlBackend == nullptr ||
                std::wcscmp(openGlBackend, L"OpenGL") != 0)
            {
                openGlUnavailable = true;
            }
            else
            {
                ExpectLayerFillNear(
                    resizedSurface.Get(),
                    resizedWidth / 2,
                    resizedHeight / 2,
                    hostedControl.p);
            }
        }

        if (iteration == 1)
        {
            ATL::CComQIPtr<IMapWinGISControlGdal> gdalControl(hostedControl);
            ASSERT_NE(gdalControl.p, nullptr);
            ATL::CComQIPtr<IConnectionPointContainer> connectionPoints(hostedControl);
            ASSERT_NE(connectionPoints.p, nullptr);
            ATL::CComPtr<IConnectionPoint> connectionPoint;
            ASSERT_TRUE(SUCCEEDED(connectionPoints->FindConnectionPoint(
                __uuidof(IMapWinGISControlEvents),
                &connectionPoint)));

            ComPtr<GdalEventSink> releaseEventSink;
            releaseEventSink.Attach(new GdalEventSink());
            ReleaseControlFromEvent releaseControl{
                &hostWindow,
                std::addressof(gdalControl)};
            releaseEventSink->SetProgressCallback(
                &ReleaseControlFromEvent::Release,
                &releaseControl);
            DWORD releaseCookie = 0;
            ASSERT_TRUE(SUCCEEDED(connectionPoint->Advise(
                releaseEventSink.Get(),
                &releaseCookie)));
            connectionPoint = nullptr;
            connectionPoints = nullptr;

            LONGLONG operationId = 0;
            ASSERT_TRUE(SUCCEEDED(StartGdalOperation(
                gdalControl,
                L"mwg-test-activex progress",
                {},
                &operationId)));

            viewObject = nullptr;
            documentWindow = nullptr;
            inPlaceFrame = nullptr;
            inPlaceSite = nullptr;
            clientSite = nullptr;
            oleObject = nullptr;
            hostedControl = nullptr;
            control = nullptr;
            host = nullptr;

            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!releaseEventSink->HasProgress(operationId) &&
                   std::chrono::steady_clock::now() < deadline)
            {
                MSG message{};
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE)
                {
                    if (message.message == WM_QUIT)
                    {
                        PostQuitMessage(static_cast<int>(message.wParam));
                        FAIL() << "Received WM_QUIT while waiting for the release event";
                    }
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
                Sleep(1);
            }
            ASSERT_TRUE(releaseEventSink->HasProgress(operationId));
            EXPECT_EQ(gdalControl.p, nullptr);
            EXPECT_EQ(hostWindow.Get(), nullptr);
        }
        else
        {
            viewObject = nullptr;
            documentWindow = nullptr;
            inPlaceFrame = nullptr;
            inPlaceSite = nullptr;
            clientSite = nullptr;
            oleObject = nullptr;
            hostedControl = nullptr;
            control = nullptr;
            host = nullptr;
            EXPECT_TRUE(hostWindow.Destroy());
        }
    }

    if (openGlUnavailable)
    {
        GTEST_SKIP() << "The registered control selected GDI for the OpenGL preference.";
    }
}

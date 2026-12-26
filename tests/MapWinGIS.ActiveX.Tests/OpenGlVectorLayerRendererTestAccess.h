// SPDX-License-Identifier: MPL-2.0

/**
 * @file OpenGlVectorLayerRendererTestAccess.h
 * @brief Provides test-only access to OpenGL recovery, meshes, and retained buffers.
 */
#pragma once

#include "OpenGlVectorLayerRenderer.h"

namespace mwg::activex::testing
{
    class OpenGlVectorLayerRendererTestAccess final
    {
    public:
        [[nodiscard]] static std::size_t StagingCapacity(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer._pixelBuffer.capacity();
        }

        [[nodiscard]] static const unsigned char* StagingData(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer._pixelBuffer.data();
        }

        [[nodiscard]] static bool IsWarmedUp(
            const OpenGlVectorLayerRenderer& renderer,
            const int width,
            const int height) noexcept
        {
            return renderer._renderingContext != nullptr &&
                renderer._framebuffer != 0 &&
                renderer._renderbuffer != 0 &&
                renderer._framebufferWidth == width &&
                renderer._framebufferHeight == height &&
                renderer._pixelBuffer.size() ==
                    static_cast<std::size_t>(width) *
                    static_cast<std::size_t>(height) * 4;
        }

        static void SimulateFailedRecovery(
            OpenGlVectorLayerRenderer& renderer, const int width, const int height) noexcept
        {
            renderer.Release();
            renderer._contextInvalid = true;
            renderer._initializationFailed = true;
            renderer._initializationFailureReason = L"Simulated context initialization failure.";
            renderer._retryTargetWidth = width;
            renderer._retryTargetHeight = height;
            renderer._initializationRetryDrawsRemaining = 60;
        }

        [[nodiscard]] static unsigned int RetryDrawsRemaining(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer._initializationRetryDrawsRemaining;
        }

        static void SimulateContextLoss(OpenGlVectorLayerRenderer& renderer) noexcept
        {
            renderer.SimulateContextLoss();
        }

        static void DisableGpuBuffers(
            OpenGlVectorLayerRenderer& renderer) noexcept
        {
            (void)renderer._bufferFunctions.release();
        }

        [[nodiscard]] static bool HasGpuBufferFunctions(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer._bufferFunctions != nullptr;
        }

        [[nodiscard]] static bool HasGpuBufferCache(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.HasGpuBufferCache();
        }

        [[nodiscard]] static std::size_t GpuBufferCacheSize(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.GpuBufferCacheSize();
        }

        [[nodiscard]] static std::size_t GpuBufferUploadCount(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.GpuBufferUploadCount();
        }

        [[nodiscard]] static std::size_t TileTextureCacheSize(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.TileTextureCacheSize();
        }

        [[nodiscard]] static std::size_t TileTextureUploadCount(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.TileTextureUploadCount();
        }

        /// Checks scene support without activating an OpenGL context.
        [[nodiscard]] static bool IsSceneSupported(
            const rendering::MapRenderScene& scene,
            const VectorRenderMode renderMode = VectorRenderMode::Fill) noexcept
        {
            return OpenGlVectorLayerRenderer::IsSceneSupported(scene, renderMode);
        }

        [[nodiscard]] static HRESULT PrepareFillMeshes(
            OpenGlVectorLayerRenderer& renderer,
            const rendering::MapRenderScene& scene) noexcept
        {
            return renderer.PrepareFillMeshes(scene);
        }

        [[nodiscard]] static std::size_t FillMeshCacheSize(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.FillMeshCacheSize();
        }

        [[nodiscard]] static std::size_t CachedGeneratedMeshStorage(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.CachedGeneratedMeshStorage();
        }

        [[nodiscard]] static std::size_t CachedGeneratedMeshStorageBytes(
            const OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.CachedGeneratedMeshStorageBytes();
        }

        static void InvalidateLayerSceneCache(
            OpenGlVectorLayerRenderer& renderer, const LayerId layerId) noexcept
        {
            renderer.ClearLayerFillMeshCache(layerId);
        }

        static void InvalidateSceneCache(
            OpenGlVectorLayerRenderer& renderer) noexcept
        {
            renderer.ClearFillMeshCache();
        }

        [[nodiscard]] static bool PruneCaches(
            OpenGlVectorLayerRenderer& renderer,
            const rendering::MapRenderScene& scene) noexcept
        {
            return renderer.PruneFillMeshCache(scene);
        }

        static void PrepareFillMeshesInBackground(
            OpenGlVectorLayerRenderer& renderer,
            const rendering::MapRenderScene& scene) noexcept
        {
            renderer.PrepareFillMeshesInBackground(scene);
        }

        [[nodiscard]] static bool PublishPreparedFillMeshes(
            OpenGlVectorLayerRenderer& renderer) noexcept
        {
            return renderer.PublishPreparedFillMeshes();
        }

        [[nodiscard]] static bool WaitForFillMeshPreparation(
            OpenGlVectorLayerRenderer& renderer,
            const std::chrono::milliseconds timeout =
                std::chrono::milliseconds(5000)) noexcept
        {
            return renderer.WaitForFillMeshPreparation(timeout);
        }

        [[nodiscard]] static
        OpenGlVectorLayerRenderer::FillMeshPreparationState
        FillMeshPreparationState(
            const OpenGlVectorLayerRenderer& renderer,
            const rendering::LayerRenderScene& layer) noexcept
        {
            return renderer.GetFillMeshPreparationState(
                layer.layerId,
                layer.scene);
        }
    };
}

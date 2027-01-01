// SPDX-License-Identifier: MPL-2.0

/**
 * @file Category.h
 * @brief Declares immutable feature categories and their ordered collection.
 *
 * Categories provide a compiled OGR expression and drawing-style snapshot for
 * one map layer. Category collection mutation is owned by Map.
 */
#pragma once

#include <compare>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "mapwingis/core/Api.h"
#include "mapwingis/rendering/LayerDrawingOptions.h"

namespace mwg
{
    class Map;

    namespace detail
    {
        struct CategoryCollectionAccess;
    }

    /// Stable identity of a category within one map layer.
    ///
    /// Assigned in increasing order, starting at 1. Identities are never
    /// reused by the same layer, even after removal or clearing.
    struct CategoryId
    {
        std::uint64_t value = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return value != 0;
        }

        friend constexpr auto operator<=>(
            const CategoryId&,
            const CategoryId&) noexcept = default;
    };

    /// One category definition owned by a map layer.
    ///
    /// The public API is immutable. Map mutation methods replace or update the
    /// underlying state after validation and expression compilation succeed.
    /// Not thread-safe.
    class MWG_CORE_API Category
    {
    public:
        ~Category();

        Category(const Category&) = delete;
        Category& operator=(const Category&) = delete;

        [[nodiscard]] CategoryId Id() const noexcept;
        [[nodiscard]] const std::string& Name() const noexcept;
        [[nodiscard]] const std::string& Expression() const noexcept;
        [[nodiscard]] const LayerDrawingOptions& DrawingOptions() const noexcept;
        [[nodiscard]] bool IsEnabled() const noexcept;

    private:
        friend class CategoryCollection;
        friend struct detail::CategoryCollectionAccess;

        class Impl;
        explicit Category(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> _impl;
    };

    /// Ordered categories for one map layer.
    ///
    /// Earlier categories have higher matching priority. The collection is
    /// exposed as const through MapLayer; only Map can mutate it. The
    /// collection is not copyable or movable and is not thread-safe.
    class MWG_CORE_API CategoryCollection
    {
    public:
        ~CategoryCollection();

        CategoryCollection(const CategoryCollection&) = delete;
        CategoryCollection& operator=(const CategoryCollection&) = delete;
        CategoryCollection(CategoryCollection&&) = delete;
        CategoryCollection& operator=(CategoryCollection&&) = delete;

        [[nodiscard]] int Count() const noexcept;

        /// Category at a 0-based position.
        /// \throws InvalidArgument when position is out of range.
        [[nodiscard]] const Category& At(int position) const;

        /// nullptr when this collection has no category with this identity.
        [[nodiscard]] const Category* Get(CategoryId id) const noexcept;

        /// First category with this exact name, or nullptr when none exists.
        [[nodiscard]] const Category* FindByName(std::string_view name) const noexcept;

    private:
        friend class MapLayer;
        friend struct detail::CategoryCollectionAccess;

        CategoryId Add(
            std::string name,
            std::string expression,
            const LayerDrawingOptions& drawingOptions,
            bool isEnabled);
        bool Remove(CategoryId id) noexcept;
        bool Clear() noexcept;
        bool Move(CategoryId id, int newPosition);
        bool SetName(CategoryId id, std::string name);
        bool SetExpression(CategoryId id, std::string expression);
        bool SetDrawingOptions(
            CategoryId id,
            const LayerDrawingOptions& drawingOptions);
        bool SetEnabled(CategoryId id, bool isEnabled) noexcept;

        class Impl;
        explicit CategoryCollection(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> _impl;
    };
}

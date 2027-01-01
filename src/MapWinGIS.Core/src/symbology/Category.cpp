// SPDX-License-Identifier: MPL-2.0

/**
 * @file Category.cpp
 * @brief Implements category collections and OGR expression compilation.
 */
#include "mapwingis/symbology/Category.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include <ogrsf_frmts.h>

#include "internal/CategoryCollectionAccess.h"
#include "internal/LayerDrawingOptionsValidation.h"
#include "internal/VectorLayerAccess.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/vector/VectorDataset.h"

namespace mwg
{
    namespace
    {
        [[nodiscard]] std::unique_ptr<OGRFeatureQuery> CompileExpression(
            const VectorLayer& source,
            const std::string& expression)
        {
            GdalEnvironment::Initialize();
            GdalEnvironment::ClearLastError();

            auto query = std::make_unique<OGRFeatureQuery>();
            OGRErr result = OGRERR_FAILURE;
            {
                const GdalEnvironment::QuietScope quiet;
                result = detail::VectorLayerAccess::CompileFeatureQuery(
                    source, *query, expression.c_str());
            }
            if (result != OGRERR_NONE)
            {
                std::string message = "Cannot compile category expression";
                if (const std::string detail =
                        GdalEnvironment::LastErrorMessage();
                    !detail.empty())
                {
                    message += ": " + detail;
                }
                throw CoreError(std::move(message));
            }
            return query;
        }
    }

    class Category::Impl
    {
    public:
        Impl(
            const CategoryId id,
            std::string name,
            std::string expression,
            LayerDrawingOptions drawingOptions,
            const bool isEnabled,
            std::unique_ptr<OGRFeatureQuery> query)
            : _id(id),
              _name(std::move(name)),
              _expression(std::move(expression)),
              _drawingOptions(std::move(drawingOptions)),
              _isEnabled(isEnabled),
              _query(std::move(query))
        {
        }

        CategoryId _id;
        std::string _name;
        std::string _expression;
        LayerDrawingOptions _drawingOptions;
        bool _isEnabled;
        std::unique_ptr<OGRFeatureQuery> _query;
    };

    Category::Category(std::unique_ptr<Impl> impl)
        : _impl(std::move(impl))
    {
    }

    Category::~Category() = default;

    CategoryId Category::Id() const noexcept
    {
        return _impl->_id;
    }

    const std::string& Category::Name() const noexcept
    {
        return _impl->_name;
    }

    const std::string& Category::Expression() const noexcept
    {
        return _impl->_expression;
    }

    const LayerDrawingOptions& Category::DrawingOptions() const noexcept
    {
        return _impl->_drawingOptions;
    }

    bool Category::IsEnabled() const noexcept
    {
        return _impl->_isEnabled;
    }

    class CategoryCollection::Impl
    {
    public:
        explicit Impl(const VectorLayer& source)
            : _source(source)
        {
        }

        [[nodiscard]] std::vector<std::unique_ptr<Category>>::iterator Find(
            const CategoryId id) noexcept
        {
            return std::find_if(
                _categories.begin(),
                _categories.end(),
                [id](const std::unique_ptr<Category>& category)
                {
                    return category->Id() == id;
                });
        }

        [[nodiscard]] std::vector<std::unique_ptr<Category>>::const_iterator Find(
            const CategoryId id) const noexcept
        {
            return std::find_if(
                _categories.begin(),
                _categories.end(),
                [id](const std::unique_ptr<Category>& category)
                {
                    return category->Id() == id;
                });
        }

        const VectorLayer& _source;
        std::vector<std::unique_ptr<Category>> _categories;
        std::uint64_t _lastId = 0;
    };

    CategoryCollection::CategoryCollection(std::unique_ptr<Impl> impl)
        : _impl(std::move(impl))
    {
    }

    CategoryCollection::~CategoryCollection() = default;

    int CategoryCollection::Count() const noexcept
    {
        return static_cast<int>(_impl->_categories.size());
    }

    const Category& CategoryCollection::At(const int position) const
    {
        if (position < 0 || position >= Count())
        {
            throw InvalidArgument("Category position out of range: " +
                                  std::to_string(position));
        }
        return *_impl->_categories[static_cast<std::size_t>(position)];
    }

    const Category* CategoryCollection::Get(const CategoryId id) const noexcept
    {
        const auto category = _impl->Find(id);
        return category != _impl->_categories.end() ? category->get() : nullptr;
    }

    const Category* CategoryCollection::FindByName(
        const std::string_view name) const noexcept
    {
        const auto category = std::find_if(
            _impl->_categories.begin(),
            _impl->_categories.end(),
            [name](const std::unique_ptr<Category>& item)
            {
                return item->Name() == name;
            });
        return category != _impl->_categories.end() ? category->get() : nullptr;
    }

    CategoryId CategoryCollection::Add(
        std::string name,
        std::string expression,
        const LayerDrawingOptions& drawingOptions,
        const bool isEnabled)
    {
        if (name.empty())
        {
            throw InvalidArgument("Cannot add a category with an empty name");
        }
        detail::ValidateDrawingOptions(drawingOptions);
        auto query = CompileExpression(_impl->_source, expression);
        if (_impl->_lastId == std::numeric_limits<std::uint64_t>::max())
        {
            throw CoreError("Category identity space is exhausted");
        }

        const CategoryId id{_impl->_lastId + 1};
        auto category = std::unique_ptr<Category>(
            new Category(std::make_unique<Category::Impl>(
                id,
                std::move(name),
                std::move(expression),
                drawingOptions,
                isEnabled,
                std::move(query))));
        _impl->_categories.push_back(std::move(category));
        _impl->_lastId = id.value;
        return id;
    }

    bool CategoryCollection::Remove(const CategoryId id) noexcept
    {
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end())
        {
            return false;
        }
        _impl->_categories.erase(category);
        return true;
    }

    bool CategoryCollection::Clear() noexcept
    {
        if (_impl->_categories.empty())
        {
            return false;
        }
        _impl->_categories.clear();
        return true;
    }

    bool CategoryCollection::Move(
        const CategoryId id,
        const int newPosition)
    {
        if (newPosition < 0 || newPosition >= Count())
        {
            throw InvalidArgument("Category position out of range: " +
                                  std::to_string(newPosition));
        }
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end())
        {
            return false;
        }
        const auto oldPosition = static_cast<int>(
            category - _impl->_categories.begin());
        if (oldPosition == newPosition)
        {
            return false;
        }

        auto selected = std::move(
            _impl->_categories[static_cast<std::size_t>(oldPosition)]);
        _impl->_categories.erase(
            _impl->_categories.begin() + static_cast<std::ptrdiff_t>(oldPosition));
        _impl->_categories.insert(
            _impl->_categories.begin() + static_cast<std::ptrdiff_t>(newPosition),
            std::move(selected));
        return true;
    }

    bool CategoryCollection::SetName(
        const CategoryId id,
        std::string name)
    {
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end())
        {
            return false;
        }
        if (name.empty())
        {
            throw InvalidArgument("Cannot set an empty category name");
        }
        if ((*category)->Name() == name)
        {
            return false;
        }
        (*category)->_impl->_name = std::move(name);
        return true;
    }

    bool CategoryCollection::SetExpression(
        const CategoryId id,
        std::string expression)
    {
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end())
        {
            return false;
        }
        if ((*category)->Expression() == expression)
        {
            return false;
        }

        auto query = CompileExpression(_impl->_source, expression);
        (*category)->_impl->_expression = std::move(expression);
        (*category)->_impl->_query = std::move(query);
        return true;
    }

    bool CategoryCollection::SetDrawingOptions(
        const CategoryId id,
        const LayerDrawingOptions& drawingOptions)
    {
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end())
        {
            return false;
        }
        detail::ValidateDrawingOptions(drawingOptions);
        if ((*category)->DrawingOptions() == drawingOptions)
        {
            return false;
        }
        (*category)->_impl->_drawingOptions = drawingOptions;
        return true;
    }

    bool CategoryCollection::SetEnabled(
        const CategoryId id,
        const bool isEnabled) noexcept
    {
        const auto category = _impl->Find(id);
        if (category == _impl->_categories.end() ||
            (*category)->IsEnabled() == isEnabled)
        {
            return false;
        }
        (*category)->_impl->_isEnabled = isEnabled;
        return true;
    }

    std::unique_ptr<CategoryCollection> detail::CategoryCollectionAccess::Create(
        const VectorLayer& source)
    {
        return std::unique_ptr<CategoryCollection>(
            new CategoryCollection(std::make_unique<CategoryCollection::Impl>(
                source)));
    }

    const Category* detail::CategoryCollectionAccess::Resolve(
        const CategoryCollection& categories,
        OGRFeature& feature)
    {
        for (const std::unique_ptr<Category>& category :
             categories._impl->_categories)
        {
            if (!category->IsEnabled())
            {
                continue;
            }

            GdalEnvironment::ClearLastError();
            const int matches = category->_impl->_query->Evaluate(&feature);
            const CPLErr errorType = CPLGetLastErrorType();
            std::string message = GdalEnvironment::LastErrorMessage();
            GdalEnvironment::RethrowLogException();
            if (errorType >= CE_Failure)
            {
                if (message.empty())
                {
                    message = "GDAL reported an evaluation failure";
                }
                throw CoreError(
                    "Cannot evaluate category '" + category->Name() +
                    "': " + message);
            }
            if (matches == TRUE)
            {
                return category.get();
            }
        }
        return nullptr;
    }
}

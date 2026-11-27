#pragma once

#include <cstddef>
#include <string>

namespace reader::weread::ui {

/** UI-neutral shelf item fields consumed by the shelf screen and view. */
struct ShelfBook {
    std::string id;
    std::string title;
    std::string author;
    std::string cover_url;
};

enum class ShelfLoadStatus { kLoaded, kAuthenticationRequired, kFailed };

/** Result of loading or refreshing a shelf model. */
struct ShelfLoadResult {
    ShelfLoadStatus status = ShelfLoadStatus::kFailed;
    std::string message;
};

/** Data source contract for shelf UI; Load may block and must run on a worker. */
class IShelfModel {
public:
    virtual ~IShelfModel() = default;

    /** Refreshes the model. Call from a background worker, never the LVGL thread. */
    virtual ShelfLoadResult Load() = 0;

    /** Read-only snapshot access after Load has completed. */
    virtual std::size_t BookCount() const = 0;
    virtual const ShelfBook& BookAt(std::size_t index) const = 0;
};

}  // namespace reader::weread::ui

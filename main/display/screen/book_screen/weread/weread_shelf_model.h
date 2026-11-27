#pragma once

#include "reader/weread_service.h"
#include "shelf_model.h"

#include <vector>

namespace reader::weread::ui {

/** WeRead-backed implementation of the UI's generic shelf data contract. */
class WeReadShelfModel final : public IShelfModel {
public:
    /** Performs blocking remote synchronization and maps results to shelf items. */
    ShelfLoadResult Load() override;

    std::size_t BookCount() const override { return books_.size(); }
    const ShelfBook& BookAt(std::size_t index) const override { return books_[index]; }

private:
    WeReadService service_;
    std::vector<ShelfBook> books_;
};

}  // namespace reader::weread::ui

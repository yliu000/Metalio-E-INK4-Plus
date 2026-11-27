#pragma once

// Kept as a source-compatibility include while shelf callers migrate to the
// source-independent contract in book_models.h.
#include "book_screen/book_models.h"

#include "reader/book_library.h"

struct ShelfDirectoryPage {
    int page = 0;
    bool ok = false;
    std::vector<reader::BookDirEntry> entries;
};

/** Temporary local UI adapter retained while book_shelf_list migrates. */
class IPagedShelfModel : public reader::book_screen::IShelfModel {
public:
    virtual void Request(const std::string& directory, int page, int size) = 0;
    virtual bool Poll(ShelfDirectoryPage& page) = 0;
    virtual int Pages() const = 0;
    virtual bool Counted() const = 0;
};

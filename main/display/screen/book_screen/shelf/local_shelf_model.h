#pragma once
#include "paged_shelf_model.h"
#include "sd_directory_page.h"

// 目录扫描与计数由 SdDirectoryPage 的 worker 完成。模型需比在途请求活得久。
class LocalShelfModel final : public IPagedShelfModel {
public:
    reader::book_screen::ShelfCapabilities Capabilities() const override { return {true, true, true, true, true}; }

    void RequestPage(const std::string& container_id, int page, int size) override {
        const std::string directory = container_id.empty() ? reader::kDefaultBooksDir : container_id;
        requested_container_ = directory;
        directory_.Request({directory}, Accept, page, size, false, nullptr, true);
    }

    void Request(const std::string& directory, int page, int size) override {
        RequestPage(directory, page, size);
    }

    bool PollPage(reader::book_screen::ShelfPage& page) override {
        SdDirectoryPage::Result result;
        if (!directory_.Poll(result)) return false;
        page = {};
        page.container_id = requested_container_;
        page.page = result.page;
        page.ok = result.ok;
        page.page_count_known = directory_.Counted();
        page.page_count = directory_.Pages();
        page.result = result.ok ? reader::book_screen::ModelResult{}
                               : reader::book_screen::ModelResult{reader::book_screen::ModelResultCode::kFailed,
                                                                  "failed to read SD card directory"};
        page.entries.reserve(result.entries.size());
        for (auto& item : result.entries) {
            reader::book_screen::ShelfEntry entry;
            entry.id = item.path;
            entry.title = item.path.substr(item.path.find_last_of('/') + 1);
            entry.kind = item.directory ? reader::book_screen::ShelfEntry::Kind::kFolder
                                        : reader::book_screen::ShelfEntry::Kind::kBook;
            if (item.directory) {
                entry.container_id = item.path;
            } else {
                reader::BookInfo info;
                info.path = item.path;
                info.title = reader::TitleFromPath(entry.title.c_str());
                info.format = reader::DetectFormatByPath(entry.title.c_str());
                info.file_size = item.bytes;
                info.mtime = item.mtime;
                entry.title = info.title;
                entry.book = std::make_shared<reader::book_screen::LocalBookModel>(std::move(info));
            }
            page.entries.push_back(std::move(entry));
        }
        return true;
    }

    bool Poll(ShelfDirectoryPage& page) override {
        reader::book_screen::ShelfPage generic;
        if (!PollPage(generic)) return false;
        page = {};
        page.page = generic.page;
        page.ok = generic.ok;
        page.entries.reserve(generic.entries.size());
        for (const auto& item : generic.entries) {
            reader::BookDirEntry entry;
            entry.path = item.id;
            entry.name = item.title;
            entry.kind = item.kind == reader::book_screen::ShelfEntry::Kind::kFolder
                             ? reader::BookDirEntry::Kind::kFolder
                             : reader::BookDirEntry::Kind::kBook;
            if (item.book) {
                const auto& metadata = item.book->Metadata();
                entry.book.path = metadata.local_path;
                entry.book.title = metadata.title;
                entry.book.author = metadata.author;
                entry.book.format = metadata.format;
                entry.book.file_size = metadata.file_size;
                entry.book.mtime = metadata.modified_at;
            }
            page.entries.push_back(std::move(entry));
        }
        return true;
    }

    void Cancel() override { directory_.Cancel(); }
    int PageCount() const override { return directory_.Pages(); }
    bool HasKnownPageCount() const override { return directory_.Counted(); }
    int Pages() const override { return PageCount(); }
    bool Counted() const override { return HasKnownPageCount(); }

private:
    std::string requested_container_;
    static bool Accept(const char* name, bool directory) {
        return directory || reader::DetectFormatByPath(name) != reader::BookFormat::kUnknown;
    }
    SdDirectoryPage directory_;
};

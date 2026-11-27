#include "book_models.h"

#include "book_screen/cover/book_cover_loader.h"
#include "reader/list_thumbnail_cache.h"
#include "sd_access.h"

#include <sys/stat.h>
#include <utility>

namespace reader::book_screen {
namespace {
bool IsCancelled(const std::atomic<bool>* cancelled) {
    return cancelled && cancelled->load(std::memory_order_acquire);
}

BookMetadata MetadataFromInfo(const BookInfo& info) {
    BookMetadata metadata;
    metadata.id = info.path;
    metadata.title = info.title;
    metadata.author = info.author;
    metadata.local_path = info.path;
    metadata.format = info.format;
    metadata.file_size = info.file_size;
    metadata.modified_at = info.mtime;
    return metadata;
}
}  // namespace

LocalReaderModel::LocalReaderModel(BookInfo info) : metadata_(MetadataFromInfo(info)) {}

ModelResult LocalReaderModel::Prepare(const BookInfo& requested_info) {
    if (!BookSession::Open(requested_info)) {
        // BookSession::Error() supplies the localized reason for local open failures.
        return {ModelResultCode::kFailed, {}};
    }
    return {};
}

std::unique_ptr<IReaderModel> LocalReaderModel::CreateReplacement() const {
    BookInfo info;
    info.path = metadata_.local_path;
    info.title = metadata_.title;
    info.author = metadata_.author;
    info.format = metadata_.format;
    return std::make_unique<LocalReaderModel>(std::move(info));
}

LocalBookModel::LocalBookModel(BookInfo info)
    : info_(std::move(info)), metadata_(MetadataFromInfo(info_)) {}

ModelResult LocalBookModel::LoadCover(int max_width, int max_height, RasterImage& out,
                                      const std::atomic<bool>* cancelled) {
    out.Reset();
    if (max_width <= 0 || max_height <= 0 || info_.path.empty()) {
        return {ModelResultCode::kFailed, "cover target or local path is invalid"};
    }
    if (IsCancelled(cancelled)) return {ModelResultCode::kCancelled, "cover request cancelled"};

    sd_access::Transaction transaction;
    if (!transaction) return {ModelResultCode::kUnavailable, "SD card is unavailable"};
    struct stat status{};
    if ((info_.file_size == 0 || info_.mtime == 0) && stat(info_.path.c_str(), &status) == 0) {
        info_.file_size = static_cast<size_t>(status.st_size);
        info_.mtime = status.st_mtime;
    }
    if (GetListThumbnail(info_.path.c_str(), max_width, max_height, info_.file_size,
                         info_.mtime, out)) {
        return {};
    }
    if (IsCancelled(cancelled)) return {ModelResultCode::kCancelled, "cover request cancelled"};
    if (!BookCoverLoader_LoadBookDetailCover(info_, max_width, max_height, out) || out.empty()) {
        out.Reset();
        return {ModelResultCode::kFailed, "local cover could not be loaded"};
    }
    if (IsCancelled(cancelled)) {
        out.Reset();
        return {ModelResultCode::kCancelled, "cover request cancelled"};
    }
    CacheListThumbnail(info_.path.c_str(), max_width, max_height, info_.file_size,
                       info_.mtime, out);
    out.BindDsc();
    return {};
}

std::unique_ptr<IReaderModel> LocalBookModel::CreateReaderModel() {
    return std::make_unique<LocalReaderModel>(info_);
}

}  // namespace reader::book_screen

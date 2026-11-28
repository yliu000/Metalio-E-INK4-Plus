#pragma once

#include "reader/book_session.h"
#include "reader/reader_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace reader::book_screen {

/** Source-independent data shown for a book. */
struct BookMetadata {
    std::string id;
    std::string title;
    std::string author;
    std::string cover_url;
    std::string local_path;
    BookFormat format = BookFormat::kUnknown;
    std::size_t file_size = 0;
    int64_t modified_at = 0;
};

/** Optional actions exposed by a shelf source. */
struct ShelfCapabilities {
    bool folders = false;
    bool delete_books = false;
    bool multi_select = false;
    bool list_view = false;
    bool requires_sd = false;
    bool refresh = false;
};

class IBookModel;

enum class ModelResultCode : uint8_t {
    kOk,
    kAuthenticationRequired,
    kUnavailable,
    kFailed,
    kUnsupported,
    kCancelled,
};

struct ModelResult {
    ModelResultCode code = ModelResultCode::kOk;
    std::string message;
    explicit operator bool() const { return code == ModelResultCode::kOk; }
};

/** A source-independent shelf row. A folder uses container_id; a book uses book. */
struct ShelfEntry {
    enum class Kind : uint8_t { kBook, kFolder };
    Kind kind = Kind::kBook;
    std::string id;
    std::string title;
    std::string container_id;
    std::shared_ptr<class IBookModel> book;
};

/** One page returned by any shelf source. */
struct ShelfPage {
    std::string container_id;
    int page = 0;
    bool ok = false;
    bool page_count_known = false;
    bool refresh_result = false;
    int page_count = 1;
    ModelResult result{ModelResultCode::kFailed, {}};
    std::vector<ShelfEntry> entries;
};

/** 书架来源共同提供的操作能力。 */
class IShelfModel : public std::enable_shared_from_this<IShelfModel> {
public:
    virtual ~IShelfModel() = default;
    virtual ShelfCapabilities Capabilities() const = 0;
    /** 非阻塞请求；数据源在自己的 worker 上读取。UI 线程调用。 */
    virtual void RequestPage(const std::string& container_id, int page, int page_size) = 0;
    /** UI 线程轮询已完成结果。 */
    virtual bool PollPage(ShelfPage& page) = 0;
    /** 启动一次后台远端刷新；仅当 capabilities.refresh 为 true 时调用。 */
    virtual void RequestRefresh() {}
    virtual void Cancel() = 0;
    virtual int PageCount() const = 0;
    virtual bool HasKnownPageCount() const = 0;
    /** 仅当 capabilities.delete_books 为 true 时支持；后台 worker 调用。 */
    virtual ModelResult DeleteEntries(const std::vector<std::string>& ids) {
        (void)ids;
        return {ModelResultCode::kUnsupported, "delete is not supported"};
    }
};

/**
 * Book contract consumed by shelf and cover UI. Cover decoding is blocking and
 * must run on a worker; the output image remains owned by the caller.
 */
class IBookModel {
public:
    virtual ~IBookModel() = default;
    virtual const BookMetadata& Metadata() const = 0;
    virtual ModelResult LoadCover(int max_width, int max_height, RasterImage& out,
                                  const std::atomic<bool>* cancelled = nullptr) = 0;
    /** Worker thread: save an offline copy when the source supports downloads. */
    virtual std::unique_ptr<class IReaderModel> CreateReaderModel() { return {}; }
};

/**
 * Reader-domain contract injected into the existing reader UI. The session is
 * source-neutral: a remote source can stage an EPUB locally before creating it.
 * Opening/closing and all BookSession I/O are worker-only unless documented by
 * BookSession itself as a non-I/O snapshot operation.
 */
class IReaderModel : public BookSession {
public:
    virtual ~IReaderModel() = default;
    virtual const BookMetadata& Metadata() const = 0;
    /** Opens/prepares source content; worker-only. The inherited BookSession API is the UI contract. */
    virtual ModelResult Prepare(const BookInfo& requested_info) = 0;
    /** Recreates the same source with a fresh BookSession after a settings-driven reopen. */
    virtual std::unique_ptr<IReaderModel> CreateReplacement() const = 0;
};

/** Local-file implementation used by the existing reader and local shelf. */
class LocalReaderModel final : public IReaderModel {
public:
    explicit LocalReaderModel(BookInfo info);
    const BookMetadata& Metadata() const override { return metadata_; }
    ModelResult Prepare(const BookInfo& requested_info) override;
    std::unique_ptr<IReaderModel> CreateReplacement() const override;

private:
    BookMetadata metadata_;
};

/** Local-book adapter for generic book and cover UI. */
class LocalBookModel final : public IBookModel {
public:
    explicit LocalBookModel(BookInfo info);
    const BookMetadata& Metadata() const override { return metadata_; }
    ModelResult LoadCover(int max_width, int max_height, RasterImage& out,
                          const std::atomic<bool>* cancelled = nullptr) override;
    std::unique_ptr<IReaderModel> CreateReaderModel() override;

private:
    BookInfo info_;
    BookMetadata metadata_;
};

}  // namespace reader::book_screen

#pragma once

#include "weread/weread_service.h"
#include "book_screen/book_models.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace reader::weread::ui {

/** A single WeRead book adapted to the source-independent book contract. */
class WeReadBookModel final : public reader::book_screen::IBookModel,
                              public std::enable_shared_from_this<WeReadBookModel> {
public:
    explicit WeReadBookModel(reader::weread::RemoteBook book);
    const reader::book_screen::BookMetadata& Metadata() const override { return metadata_; }
    reader::book_screen::ModelResult LoadCover(int max_width, int max_height,
                                                reader::RasterImage& out,
                                                const std::atomic<bool>* cancelled = nullptr) override;
    std::unique_ptr<reader::book_screen::IReaderModel> CreateReaderModel() override;

private:
    reader::weread::RemoteBook remote_;
    reader::book_screen::BookMetadata metadata_;
};

/** WeRead reader session. Prepare downloads an EPUB if needed, then opens it. */
class WeReadReaderModel final : public reader::book_screen::IReaderModel {
public:
    explicit WeReadReaderModel(reader::weread::RemoteBook book, std::string local_path = {},
                               bool resolve_cached_metadata = false);
    const reader::book_screen::BookMetadata& Metadata() const override { return metadata_; }
    reader::book_screen::ModelResult Prepare(const reader::BookInfo& requested_info) override;
    std::unique_ptr<reader::book_screen::IReaderModel> CreateReplacement() const override;

private:
    void OnProgressSaved() override;
    bool ApplyRemoteProgress(const reader::weread::RemoteProgress& progress);
    static void OnDownloadProgress(int preparation_percent, void* context);
    reader::weread::RemoteBook remote_;
    std::string local_path_override_;
    bool resolve_cached_metadata_ = false;
    reader::book_screen::BookMetadata metadata_;
    std::shared_ptr<const reader::weread::ProgressContext> progress_context_;
    uint32_t session_reading_seconds_start_ = 0;
    uint32_t progress_sync_session_id_ = 0;
};

/** WeRead-backed implementation of the UI's generic shelf data contract. */
class WeReadShelfModel final : public reader::book_screen::IShelfModel {
public:
    explicit WeReadShelfModel(bool sync_on_open = false, bool offline_only = false)
        : sync_on_open_(sync_on_open), offline_only_(offline_only) {}
    reader::book_screen::ShelfCapabilities Capabilities() const override {
        reader::book_screen::ShelfCapabilities capabilities;
        capabilities.refresh = true;
        return capabilities;
    }

    void RequestPage(const std::string& container_id, int page, int page_size) override;
    bool PollPage(reader::book_screen::ShelfPage& page) override;
    void RequestRefresh() override;
    void Cancel() override;
    int PageCount() const override;
    bool HasKnownPageCount() const override;

private:
    struct PageRequest;
    static void PageWorker(void* context);
    reader::book_screen::ModelResult Load(bool force_sync = false);
    reader::book_screen::ModelResult Refresh();
    void StartWorker(bool refresh);
    void PublishPage(const reader::book_screen::ModelResult& load_result, bool refresh_result);
    void SetEntries(std::vector<reader::weread::RemoteBook> remote_books);

    WeReadService service_;
    std::vector<reader::book_screen::ShelfEntry> entries_;
    mutable std::mutex page_mutex_;
    reader::book_screen::ShelfPage ready_page_;
    bool page_ready_ = false;
    bool page_loading_ = false;
    bool page_count_known_ = false;
    bool page_worker_alive_ = false;
    bool page_cancelled_ = false;
    std::atomic<uint32_t> page_generation_{0};
    bool sync_on_open_ = false;
    bool offline_only_ = false;
    int latest_page_ = 0;
    int latest_page_size_ = 9;
};

}  // namespace reader::weread::ui

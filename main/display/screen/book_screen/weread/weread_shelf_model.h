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
    explicit WeReadReaderModel(reader::weread::RemoteBook book);
    const reader::book_screen::BookMetadata& Metadata() const override { return metadata_; }
    reader::book_screen::ModelResult Prepare(const reader::BookInfo& requested_info) override;
    std::unique_ptr<reader::book_screen::IReaderModel> CreateReplacement() const override;

private:
    void OnProgressSaved() override;
    bool ApplyRemoteProgress(const reader::weread::RemoteProgress& progress);
    static void OnDownloadProgress(int preparation_percent, void* context);
    reader::weread::RemoteBook remote_;
    reader::book_screen::BookMetadata metadata_;
    std::shared_ptr<const reader::weread::ProgressContext> progress_context_;
    uint32_t session_reading_seconds_start_ = 0;
    uint32_t progress_sync_session_id_ = 0;
};

/** WeRead-backed implementation of the UI's generic shelf data contract. */
class WeReadShelfModel final : public reader::book_screen::IShelfModel {
public:
    reader::book_screen::ShelfCapabilities Capabilities() const override { return {}; }

    void RequestPage(const std::string& container_id, int page, int page_size) override;
    bool PollPage(reader::book_screen::ShelfPage& page) override;
    void Cancel() override;
    int PageCount() const override;
    bool HasKnownPageCount() const override;

private:
    struct PageRequest;
    static void PageWorker(void* context);
    reader::book_screen::ModelResult Load();
    void PublishPage(const reader::book_screen::ModelResult& load_result);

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
    int latest_page_ = 0;
    int latest_page_size_ = 9;
};

}  // namespace reader::weread::ui

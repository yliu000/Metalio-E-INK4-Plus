#include "weread_shelf_model.h"
#include "reader/epub_document.h"
#include "sd_access.h"
#include <sys/stat.h>
#include <cerrno>

#include "reader/http_download_file.h"
#include "reader/image_util.h"

#include <utility>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <new>
#include <esp_log.h>

namespace reader::weread::ui {
namespace {
bool IsCancelled(void* context) {
    const auto* cancelled = static_cast<const std::atomic<bool>*>(context);
    return cancelled && cancelled->load(std::memory_order_acquire);
}

const char* ErrorText(reader::weread::Error error) {
    using reader::weread::Error;
    switch (error) {
        case Error::kNetwork: return "网络连接失败，请检查网络后返回重试";
        case Error::kSessionExpired: return "登录已失效，请重新扫码";
        case Error::kLoginRequired: return "尚未登录微信读书";
        case Error::kStorage: return "SD 卡读写失败";
        case Error::kProtocol: return "微信读书返回的数据无法识别";
        default: return "微信读书请求失败，请返回后重试";
    }
}
}  // namespace

std::unique_ptr<reader::book_screen::IReaderModel> WeReadBookModel::CreateReaderModel() {
    return std::make_unique<WeReadReaderModel>(remote_);
}

WeReadReaderModel::WeReadReaderModel(reader::weread::RemoteBook book) : remote_(std::move(book)) {
    metadata_.id = remote_.book_id;
    metadata_.title = remote_.title;
    metadata_.author = remote_.author;
    metadata_.format = reader::BookFormat::kEpub;
}

void WeReadReaderModel::OnDownloadProgress(int percent, void* context) {
    static_cast<WeReadReaderModel*>(context)->ReportPreparationProgress(
        5 + percent * 65 / 100, "正在下载微信读书内容");
}

reader::book_screen::ModelResult WeReadReaderModel::Prepare(const reader::BookInfo& requested_info) {
    using ServiceError = reader::weread::Error;
    const auto path = WeReadStore{}.LocalEpubPath(remote_);
    metadata_.local_path = path;
    ReportPreparationProgress(2, "正在检查本地 EPUB");
    if (path.empty()) return {reader::book_screen::ModelResultCode::kFailed, "无效的书籍路径"};
    bool cached_epub_valid = false;
    {
        sd_access::Transaction access;
        if (!access) return {reader::book_screen::ModelResultCode::kUnavailable, "无法访问 SD 卡"};
        struct stat file{};
        if (stat(path.c_str(), &file) == 0) {
            reader::EpubDocument epub;
            cached_epub_valid = epub.Open(path.c_str(), false) && epub.SpineCount() > 0;
            if (!cached_epub_valid)
                ESP_LOGW("WeRead", "cached EPUB validation failed; fetching replacement");
        } else if (errno != ENOENT) {
            return {reader::book_screen::ModelResultCode::kUnavailable, "无法检查本地书籍"};
        }
    }
    if (cached_epub_valid) {
        ESP_LOGI("WeRead", "opening cached EPUB");
        reader::BookInfo local = requested_info;
        local.path = path;
        local.format = reader::BookFormat::kEpub;
        if (!Open(local)) {
            ESP_LOGW("WeRead", "cached EPUB BookSession open failed error=%d",
                     static_cast<int>(static_cast<reader::BookSession&>(*this).Error()));
            return {reader::book_screen::ModelResultCode::kFailed, "本地 EPUB 打开失败"};
        }
        // Do not hold an SD transaction while waiting for the remote progress API.
        WeReadService service;
        reader::weread::RemoteProgress progress;
        ServiceError error = ServiceError::kNone;
        if (service.GetProgress(remote_.book_id, progress, error) && progress.has_position &&
            !HasSavedReadingPosition()) {
            GoToReadingProgress(static_cast<int>(progress.fraction * 1000.0f));
            ReportPreparationProgress(90, "正在同步阅读进度");
        } else if (error != Error::kNone) {
            ESP_LOGW("WeRead", "remote progress unavailable error=%d", static_cast<int>(error));
        }
        return {};
    }
    WeReadService service;
    const ServiceError error = service.DownloadBook(remote_, OnDownloadProgress, this);
    if (error == ServiceError::kNone) {
        ReportPreparationProgress(75, "正在解析下载的 EPUB");
        reader::BookInfo local = requested_info;
        local.path = path;
        local.format = reader::BookFormat::kEpub;
        if (Open(local)) {
            WeReadService progress_service;
            reader::weread::RemoteProgress progress;
            ServiceError progress_error = ServiceError::kNone;
            if (progress_service.GetProgress(remote_.book_id, progress, progress_error) &&
                progress.has_position && !HasSavedReadingPosition()) {
                GoToReadingProgress(static_cast<int>(progress.fraction * 1000.0f));
                ReportPreparationProgress(90, "正在同步阅读进度");
            } else if (progress_error != Error::kNone) {
                ESP_LOGW("WeRead", "remote progress unavailable error=%d", static_cast<int>(progress_error));
            }
            return {};
        }
        ESP_LOGW("WeRead", "downloaded EPUB BookSession open failed error=%d",
                 static_cast<int>(static_cast<reader::BookSession&>(*this).Error()));
        return {reader::book_screen::ModelResultCode::kFailed, "下载完成但 EPUB 无法打开"};
    }
    ESP_LOGW("WeRead", "book download failed error=%d", static_cast<int>(error));
    if (error == ServiceError::kUnavailable)
        return {reader::book_screen::ModelResultCode::kUnavailable, "当前无法下载这本书"};
    if (error == ServiceError::kCancelled)
        return {reader::book_screen::ModelResultCode::kCancelled, "下载已中止"};
    return {reader::book_screen::ModelResultCode::kFailed, ErrorText(error)};
}

std::unique_ptr<reader::book_screen::IReaderModel> WeReadReaderModel::CreateReplacement() const {
    return std::make_unique<WeReadReaderModel>(remote_);
}

WeReadBookModel::WeReadBookModel(reader::weread::RemoteBook book)
    : remote_(std::move(book)) {
    metadata_.id = remote_.book_id;
    metadata_.title = remote_.title;
    metadata_.author = remote_.author;
    metadata_.cover_url = remote_.cover_url;
    metadata_.format = reader::BookFormat::kEpub;
    metadata_.local_path = WeReadStore{}.LocalEpubPath(remote_);
}

reader::book_screen::ModelResult WeReadBookModel::LoadCover(
    int max_width, int max_height, reader::RasterImage& out,
    const std::atomic<bool>* cancelled) {
    using reader::book_screen::ModelResult;
    using reader::book_screen::ModelResultCode;
    out.Reset();
    if (remote_.cover_url.empty() || max_width <= 0 || max_height <= 0) {
        return {ModelResultCode::kFailed, "cover URL or target size is invalid"};
    }
    if (cancelled && cancelled->load(std::memory_order_acquire)) {
        return {ModelResultCode::kCancelled, "cover request cancelled"};
    }

    std::string error;
    auto downloaded = reader::DownloadHttpToCache(
        remote_.cover_url.c_str(), error, nullptr,
        cancelled ? IsCancelled : nullptr, const_cast<std::atomic<bool>*>(cancelled),
        reader::HttpCacheApp::Books);
    if (!downloaded) {
        const auto code = cancelled && cancelled->load(std::memory_order_acquire)
                              ? ModelResultCode::kCancelled
                              : ModelResultCode::kUnavailable;
        return {code, error.empty() ? "cover download failed" : std::move(error)};
    }
    if (cancelled && cancelled->load(std::memory_order_acquire)) {
        return {ModelResultCode::kCancelled, "cover request cancelled"};
    }
    if (!reader::DecodeImageFileToL8(downloaded->path.c_str(), max_width, max_height, out,
                                    cancelled ? IsCancelled : nullptr,
                                    const_cast<std::atomic<bool>*>(cancelled))) {
        out.Reset();
        const auto code = cancelled && cancelled->load(std::memory_order_acquire)
                              ? ModelResultCode::kCancelled
                              : ModelResultCode::kFailed;
        return {code, "cover image could not be decoded"};
    }
    out.BindDsc();
    return {};
}

reader::book_screen::ModelResult WeReadShelfModel::Load() {
    std::vector<reader::weread::RemoteBook> remote_books;
    reader::weread::Error error = reader::weread::Error::kNone;
    if (!service_.SyncShelf(remote_books, error)) {
        if (error == reader::weread::Error::kSessionExpired || error == reader::weread::Error::kLoginRequired)
            return {reader::book_screen::ModelResultCode::kAuthenticationRequired, ErrorText(error)};
        return {reader::book_screen::ModelResultCode::kUnavailable, ErrorText(error)};
    }

    std::vector<reader::book_screen::ShelfEntry> entries;
    entries.reserve(remote_books.size());
    for (auto& book : remote_books) {
        auto model = std::make_shared<WeReadBookModel>(std::move(book));
        const auto& metadata = model->Metadata();
        reader::book_screen::ShelfEntry entry;
        entry.kind = reader::book_screen::ShelfEntry::Kind::kBook;
        entry.id = metadata.id;
        entry.title = metadata.title;
        entry.book = model;
        entries.push_back(std::move(entry));
    }
    {
        std::lock_guard<std::mutex> lock(page_mutex_);
        entries_ = std::move(entries);
        page_count_known_ = true;
    }
    return {};
}

struct WeReadShelfModel::PageRequest {
    std::shared_ptr<WeReadShelfModel> model;
};

void WeReadShelfModel::RequestPage(const std::string& container_id, int page, int page_size) {
    bool start_worker = false;
    {
        std::lock_guard<std::mutex> lock(page_mutex_);
        page_generation_.fetch_add(1, std::memory_order_acq_rel);
        latest_page_ = std::max(0, page);
        latest_page_size_ = std::max(1, page_size);
        page_ready_ = false;
        page_loading_ = true;
        page_cancelled_ = false;
        ready_page_ = {};
        ready_page_.container_id = container_id;
        if (!container_id.empty()) {
            ready_page_.ok = false;
            ready_page_.result = {reader::book_screen::ModelResultCode::kUnsupported,
                                  "WeRead does not support folders"};
            page_ready_ = true;
            page_loading_ = false;
            return;
        }
        if (!page_worker_alive_) {
            page_worker_alive_ = true;
            start_worker = true;
        }
    }
    if (!start_worker) return;

    std::shared_ptr<WeReadShelfModel> self;
    try {
        self = std::static_pointer_cast<WeReadShelfModel>(shared_from_this());
    } catch (const std::bad_weak_ptr&) {
        std::lock_guard<std::mutex> lock(page_mutex_);
        ready_page_.result = {reader::book_screen::ModelResultCode::kFailed,
                              "WeReadShelfModel must be owned by shared_ptr"};
        page_ready_ = true;
        page_loading_ = false;
        page_worker_alive_ = false;
        return;
    }
    auto request = std::unique_ptr<PageRequest>(new (std::nothrow) PageRequest{std::move(self)});
    if (!request || xTaskCreatePinnedToCore(PageWorker, "weread_shelf_page", 16 * 1024,
                                             request.get(), tskIDLE_PRIORITY + 2, nullptr, 0) != pdPASS) {
        std::lock_guard<std::mutex> lock(page_mutex_);
        ready_page_.ok = false;
        ready_page_.result = {reader::book_screen::ModelResultCode::kFailed,
                              "could not start WeRead shelf worker"};
        page_ready_ = true;
        page_loading_ = false;
        page_worker_alive_ = false;
        return;
    }
    request.release();
}

void WeReadShelfModel::PageWorker(void* raw) {
    std::unique_ptr<PageRequest> request(static_cast<PageRequest*>(raw));
    const auto load_result = request->model->Load();
    request->model->PublishPage(load_result);
    vTaskDelete(nullptr);
}

void WeReadShelfModel::PublishPage(const reader::book_screen::ModelResult& load_result) {
    std::lock_guard<std::mutex> lock(page_mutex_);
    if (page_cancelled_) {
        page_worker_alive_ = false;
        return;
    }
    const int page = latest_page_;
    const int page_size = latest_page_size_;
    ready_page_ = {};
    ready_page_.page = page;
    ready_page_.page_count_known = static_cast<bool>(load_result);
    ready_page_.page_count = std::max(1, static_cast<int>((entries_.size() + page_size - 1) / page_size));
    ready_page_.ok = static_cast<bool>(load_result);
    if (!ready_page_.ok) {
        ready_page_.result = load_result;
    } else {
        ready_page_.result = {};
        const size_t start = static_cast<size_t>(page) * static_cast<size_t>(page_size);
        const size_t end = std::min(entries_.size(), start + static_cast<size_t>(page_size));
        if (start < end) {
            ready_page_.entries.insert(ready_page_.entries.end(), entries_.begin() + start,
                                       entries_.begin() + end);
        }
    }
    page_ready_ = true;
    page_loading_ = false;
    page_worker_alive_ = false;
}

bool WeReadShelfModel::PollPage(reader::book_screen::ShelfPage& page) {
    std::lock_guard<std::mutex> lock(page_mutex_);
    if (!page_ready_) return false;
    page = std::move(ready_page_);
    ready_page_ = {};
    page_ready_ = false;
    return true;
}

void WeReadShelfModel::Cancel() {
    std::lock_guard<std::mutex> lock(page_mutex_);
    page_generation_.fetch_add(1, std::memory_order_acq_rel);
    page_cancelled_ = true;
    page_ready_ = false;
    page_loading_ = false;
}

int WeReadShelfModel::PageCount() const {
    std::lock_guard<std::mutex> lock(page_mutex_);
    return std::max(1, static_cast<int>((entries_.size() + latest_page_size_ - 1) / latest_page_size_));
}

bool WeReadShelfModel::HasKnownPageCount() const {
    std::lock_guard<std::mutex> lock(page_mutex_);
    return !page_loading_ && page_count_known_;
}

}  // namespace reader::weread::ui

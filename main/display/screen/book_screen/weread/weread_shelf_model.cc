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
#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace reader::weread::ui {
namespace {
struct PendingReadReport {
    std::string book_id;
    std::shared_ptr<const reader::weread::ProgressContext> context;
    int chapter_index = 0;
    int page_index = 0;
    int page_count = 1;
    uint32_t chapter_offset = 0;
    uint32_t session_id = 0;
    int progress_percent = 0;
    uint32_t reading_seconds = 0;
    std::string summary;
};
std::mutex report_mutex;
std::optional<PendingReadReport> pending_report;
bool report_worker_alive = false;
std::unordered_map<std::string, uint32_t> reported_reading_seconds;
std::unordered_set<uint32_t> progress_verification_attempted;
std::atomic<uint32_t> next_report_session_id{1};

void ReadReportWorker(void*) {
    ESP_LOGI("WeRead", "progress worker started");
    for (;;) {
        std::optional<PendingReadReport> report;
        {
            std::lock_guard<std::mutex> lock(report_mutex);
            report.swap(pending_report);
            if (!report) {
                report_worker_alive = false;
                break;
            }
        }
        reader::weread::WeReadService service;
        reader::weread::Error error = reader::weread::Error::kNone;
        uint32_t delta_seconds = report->reading_seconds;
        {
            std::lock_guard<std::mutex> lock(report_mutex);
            const auto key = report->book_id + "#" + std::to_string(report->session_id);
            auto& last = reported_reading_seconds[key];
            delta_seconds = report->reading_seconds >= last ? report->reading_seconds - last : 0;
        }
        if (!service.ReportProgress(report->book_id, *report->context, report->chapter_index,
                                    report->chapter_offset,
                                    report->progress_percent, delta_seconds, report->summary, error)) {
            ESP_LOGW("WeRead", "progress upload failed book=%s chapter=%d progress=%d offset=%u rt=%u error=%d",
                     report->book_id.c_str(), report->chapter_index, report->progress_percent,
                     static_cast<unsigned>(report->chapter_offset), static_cast<unsigned>(delta_seconds),
                     static_cast<int>(error));
        } else {
            {
                std::lock_guard<std::mutex> lock(report_mutex);
                reported_reading_seconds[report->book_id + "#" + std::to_string(report->session_id)] =
                    report->reading_seconds;
            }
            ESP_LOGI("WeRead", "progress upload complete book=%s chapter=%d progress=%d offset=%u rt=%u",
                     report->book_id.c_str(), report->chapter_index, report->progress_percent,
                     static_cast<unsigned>(report->chapter_offset), static_cast<unsigned>(delta_seconds));
            bool verify_remote = false;
            {
                std::lock_guard<std::mutex> lock(report_mutex);
                verify_remote = progress_verification_attempted.insert(report->session_id).second;
            }
            if (verify_remote) {
                // One read-back per reader session distinguishes HTTP success
                // from a progress position actually visible to other clients.
                vTaskDelay(pdMS_TO_TICKS(800));
                reader::weread::RemoteProgress remote;
                reader::weread::Error verify_error = reader::weread::Error::kNone;
                if (service.GetProgress(report->book_id, remote, verify_error)) {
                    const bool same_chapter = !remote.chapter_uid.empty() &&
                                              remote.chapter_uid == report->context->chapter_uids[
                                                  std::clamp(report->chapter_index, 0,
                                                      static_cast<int>(report->context->chapter_uids.size()) - 1)];
                    ESP_LOGI("WeRead", "progress read-back book=%s has_position=%d progress=%.1f chapter=%s offset=%u update_time=%llu expected_chapter=%s expected_offset=%u expected_progress=%d chapter_match=%d",
                             report->book_id.c_str(), remote.has_position ? 1 : 0,
                             remote.fraction * 100.0f, remote.chapter_uid.c_str(),
                             static_cast<unsigned>(remote.chapter_offset),
                             static_cast<unsigned long long>(remote.update_time),
                             report->context->chapter_uids[std::clamp(report->chapter_index, 0,
                                 static_cast<int>(report->context->chapter_uids.size()) - 1)].c_str(),
                             static_cast<unsigned>(report->chapter_offset), report->progress_percent,
                             same_chapter ? 1 : 0);
                } else {
                    ESP_LOGW("WeRead", "progress read-back failed book=%s error=%d",
                             report->book_id.c_str(), static_cast<int>(verify_error));
                }
            }
        }
    }
    ESP_LOGI("WeRead", "progress worker stopped stack_hwm=%u bytes",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    vTaskDelete(nullptr);
}

void QueueReadReport(PendingReadReport report) {
    std::lock_guard<std::mutex> lock(report_mutex);
    const bool coalesced = pending_report.has_value();
    pending_report = std::move(report); // Coalesce rapid turns/checkpoints to the newest position.
    ESP_LOGI("WeRead", "progress snapshot queued book=%s chapter=%d page=%d/%d progress=%d offset=%u coalesced=%d",
             pending_report->book_id.c_str(), pending_report->chapter_index,
             pending_report->page_index + 1, pending_report->page_count, pending_report->progress_percent,
             static_cast<unsigned>(pending_report->chapter_offset),
             coalesced ? 1 : 0);
    if (report_worker_alive) return;
    report_worker_alive = true;
    if (xTaskCreate(ReadReportWorker, "weread_progress", 16 * 1024, nullptr, 3, nullptr) != pdPASS) {
        report_worker_alive = false;
        pending_report.reset();
        ESP_LOGW("WeRead", "could not start progress report worker");
    }
}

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

bool RemoteProgressIsNewer(const reader::weread::RemoteProgress& remote,
                           const reader::BookSession& local) {
    if (!remote.has_position) {
        ESP_LOGI("WeRead", "progress comparison: remote has no saved position");
        return false;
    }
    if (!local.HasSavedReadingPosition()) {
        ESP_LOGI("WeRead", "progress comparison: remote selected because local position is absent remote_pct=%.1f",
                 remote.fraction * 100.0f);
        return true;
    }
    if (remote.update_time == 0) {
        ESP_LOGI("WeRead", "progress comparison: local selected because remote updateTime is absent");
        return false;
    }
    // WeRead updateTime may be reported in milliseconds or seconds.
    const uint64_t remote_seconds = remote.update_time > 100000000000ULL
                                        ? remote.update_time / 1000
                                        : remote.update_time;
    const auto local_seconds = static_cast<uint64_t>(local.SavedReadingPositionTime());
    const bool remote_newer = remote_seconds > local_seconds;
    ESP_LOGI("WeRead", "progress comparison: selected=%s remote_pct=%.1f remote_chapter=%s remote_offset=%u remote_time=%llu local_time=%llu",
             remote_newer ? "remote" : "local", remote.fraction * 100.0f,
             remote.chapter_uid.c_str(), static_cast<unsigned>(remote.chapter_offset),
             static_cast<unsigned long long>(remote_seconds), static_cast<unsigned long long>(local_seconds));
    return remote_newer;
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

void WeReadReaderModel::OnProgressSaved() {
    if (!progress_context_ || progress_context_->chapter_uids.empty()) {
        ESP_LOGW("WeRead", "progress snapshot not queued book=%s reason=no remote progress context",
                 remote_.book_id.c_str());
        return;
    }
    PendingReadReport report;
    report.book_id = remote_.book_id;
    report.context = progress_context_;
    report.chapter_index = ChapterIndex();
    report.page_index = CurrentPageIndex();
    report.page_count = std::max(1, PageCount());
    report.session_id = progress_sync_session_id_;
    if (report.chapter_index >= 0 &&
        static_cast<size_t>(report.chapter_index) < progress_context_->chapter_word_counts.size()) {
        // The converted EPUB has no source character map. Estimate WeRead's
        // word offset from the chapter's catalog wordCount and local page ratio.
        const auto total_words = progress_context_->chapter_word_counts[report.chapter_index];
        report.chapter_offset = static_cast<uint32_t>(
            static_cast<uint64_t>(total_words) * std::max(0, report.page_index) / report.page_count);
    }
    report.progress_percent = std::clamp(ReadingProgressX10() / 10, 0, 100);
    const uint32_t total_seconds = ReadingSeconds();
    report.reading_seconds = total_seconds >= session_reading_seconds_start_
                                 ? total_seconds - session_reading_seconds_start_ : 0;
    if (const auto* page = CurrentPageData()) {
        size_t summary_chars = 0;
        for (const auto& item : page->items) {
            if (item.kind != reader::ContentKind::kText) continue;
            for (size_t pos = 0; pos < item.text.size() && summary_chars < 20;) {
                const unsigned char lead = static_cast<unsigned char>(item.text[pos]);
                const size_t width = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2 :
                                     (lead & 0xf0) == 0xe0 ? 3 : (lead & 0xf8) == 0xf0 ? 4 : 1;
                if (pos + width > item.text.size()) break;
                report.summary.append(item.text, pos, width);
                ++summary_chars;
                pos += width;
            }
            if (summary_chars >= 20) break;
        }
    }
    QueueReadReport(std::move(report));
}

bool WeReadReaderModel::ApplyRemoteProgress(const reader::weread::RemoteProgress& progress) {
    if (!progress.has_position) return false;
    bool restored = false;
    int local_chapter = -1;
    int chapter_progress_x10 = 0;

    if (progress_context_ && !progress.chapter_uid.empty()) {
        const auto& chapters = progress_context_->chapter_uids;
        const auto found = std::find(chapters.begin(), chapters.end(), progress.chapter_uid);
        if (found != chapters.end()) {
            local_chapter = static_cast<int>(found - chapters.begin());
            if (static_cast<size_t>(local_chapter) < progress_context_->chapter_word_counts.size()) {
                const uint32_t word_count = progress_context_->chapter_word_counts[local_chapter];
                if (word_count > 0) {
                    chapter_progress_x10 = static_cast<int>(std::min<uint64_t>(
                        1000, static_cast<uint64_t>(progress.chapter_offset) * 1000 / word_count));
                    restored = GoToChapterProgress(local_chapter, chapter_progress_x10);
                }
            }
        }
    }

    if (!restored) {
        ESP_LOGW("WeRead", "remote chapter position unavailable; falling back to book percentage book=%s uid=%s pct=%.1f",
                 remote_.book_id.c_str(), progress.chapter_uid.c_str(), progress.fraction * 100.0f);
        restored = GoToReadingProgress(static_cast<int>(progress.fraction * 1000.0f));
    } else {
        ESP_LOGI("WeRead", "remote chapter position restored book=%s uid=%s chapter=%d chapter_pct=%.1f offset=%u",
                 remote_.book_id.c_str(), progress.chapter_uid.c_str(), local_chapter,
                 chapter_progress_x10 / 10.0f, static_cast<unsigned>(progress.chapter_offset));
    }
    if (!restored)
        ESP_LOGW("WeRead", "remote progress navigation failed book=%s pct=%.1f",
                 remote_.book_id.c_str(), progress.fraction * 100.0f);
    return restored;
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
        session_reading_seconds_start_ = ReadingSeconds();
        progress_sync_session_id_ = next_report_session_id.fetch_add(1, std::memory_order_relaxed);
        {
            WeReadService context_service;
            ServiceError context_error = ServiceError::kNone;
            reader::weread::ProgressContext context;
            if (context_service.LoadProgressContext(remote_.book_id, context, context_error))
                progress_context_ = std::make_shared<reader::weread::ProgressContext>(std::move(context));
            else {
                progress_context_.reset();
                ESP_LOGW("WeRead", "remote write-progress context unavailable error=%d",
                         static_cast<int>(context_error));
            }
        }
        // Do not hold an SD transaction while waiting for the remote progress API.
        WeReadService service;
        reader::weread::RemoteProgress progress;
        ServiceError error = ServiceError::kNone;
        if (service.GetProgress(remote_.book_id, progress, error) &&
            RemoteProgressIsNewer(progress, *this)) {
            ESP_LOGI("WeRead", "applying remote progress fraction=%.4f remote_chapter=%s remote_offset=%u remote_time=%llu local_time=%lld",
                     progress.fraction, progress.chapter_uid.c_str(), static_cast<unsigned>(progress.chapter_offset),
                     static_cast<unsigned long long>(progress.update_time),
                     static_cast<long long>(SavedReadingPositionTime()));
            ApplyRemoteProgress(progress);
            ReportPreparationProgress(90, "正在同步阅读进度");
        } else if (progress.has_position) {
            ESP_LOGI("WeRead", "keeping local progress local_time=%lld remote_time=%llu",
                     static_cast<long long>(SavedReadingPositionTime()),
                     static_cast<unsigned long long>(progress.update_time));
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
            session_reading_seconds_start_ = ReadingSeconds();
            progress_sync_session_id_ = next_report_session_id.fetch_add(1, std::memory_order_relaxed);
            {
                WeReadService context_service;
                ServiceError context_error = ServiceError::kNone;
                reader::weread::ProgressContext context;
                if (context_service.LoadProgressContext(remote_.book_id, context, context_error))
                    progress_context_ = std::make_shared<reader::weread::ProgressContext>(std::move(context));
                else {
                    progress_context_.reset();
                    ESP_LOGW("WeRead", "remote write-progress context unavailable error=%d",
                             static_cast<int>(context_error));
                }
            }
            WeReadService progress_service;
            reader::weread::RemoteProgress progress;
            ServiceError progress_error = ServiceError::kNone;
            if (progress_service.GetProgress(remote_.book_id, progress, progress_error) &&
                RemoteProgressIsNewer(progress, *this)) {
                ESP_LOGI("WeRead", "applying remote progress fraction=%.4f remote_chapter=%s remote_offset=%u remote_time=%llu local_time=%lld",
                         progress.fraction, progress.chapter_uid.c_str(), static_cast<unsigned>(progress.chapter_offset),
                         static_cast<unsigned long long>(progress.update_time),
                         static_cast<long long>(SavedReadingPositionTime()));
                ApplyRemoteProgress(progress);
                ReportPreparationProgress(90, "正在同步阅读进度");
            } else if (progress.has_position) {
                ESP_LOGI("WeRead", "keeping local progress local_time=%lld remote_time=%llu",
                         static_cast<long long>(SavedReadingPositionTime()),
                         static_cast<unsigned long long>(progress.update_time));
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

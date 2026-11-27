#include "weread_shelf_screen.h"

#include "book_screen/book_screen.h"
#include "book_screen/weread/weread_login_screen.h"
#include "weread_shelf_model.h"
#include "fontpack_lvgl.h"
#include "haptic_feedback.h"
#include "reader/weread_service.h"
#include "screen_common.h"
#include "ui_scale.h"
#include "vk_key_handler.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <lvgl.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <utility>

namespace {
struct UiMessage {
    uint32_t generation = 0;
    reader::weread::ui::ShelfLoadResult result;
    std::shared_ptr<reader::weread::ui::IShelfModel> model;
};
struct ShelfWorkerContext {
    uint32_t generation = 0;
    std::shared_ptr<reader::weread::ui::IShelfModel> model;
};
struct BookSelection {
    std::string book_id;
    uint32_t generation = 0;
};

constexpr const char* TAG = "WeReadShelf";
constexpr int kColumns = 3;
constexpr lv_coord_t kGridGapX = UiSx(12);
constexpr lv_coord_t kGridGapY = UiSy(16);
constexpr lv_coord_t kGridPad = UiSx(5);
constexpr lv_coord_t kHeaderHeight = UiSy(42);
constexpr lv_coord_t kCardInfoHeight = UiSy(58);

std::atomic<uint32_t> s_generation{0};
std::atomic<bool> s_worker_alive{false};
lv_obj_t* s_status = nullptr;
lv_obj_t* s_shelf = nullptr;

// Coordination forward declaration: worker results are always applied on the UI thread.
void PostMessage(std::unique_ptr<UiMessage> message);

// -----------------------------------------------------------------------------
// UI: callbacks and widgets. Every function in this section runs on the UI thread.
// -----------------------------------------------------------------------------
void OpenLoginScreen() {
    ScreenLoadReplace(CreateWeReadLoginScreen(
        static_cast<WeReadScreenFactory>(CreateWeReadShelfScreen), BookScreen::Create));
}

void OnBookSelected(lv_event_t* event) {
    auto* selection = static_cast<BookSelection*>(lv_event_get_user_data(event));
    if (!selection || selection->generation != s_generation.load(std::memory_order_acquire)) return;
    ESP_LOGI(TAG, "shelf item selected book_id=%s", selection->book_id.c_str());
    if (s_status) lv_label_set_text(s_status, "已选择书籍，下载并打开功能尚未接入");
}

void OnBookCardDeleted(lv_event_t* event) {
    delete static_cast<BookSelection*>(lv_event_get_user_data(event));
}

void OnScreenDeleted(lv_event_t* event) {
    const auto generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    uint32_t expected = generation;
    if (s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel)) {
        s_status = nullptr;
        s_shelf = nullptr;
    }
}

void OnBack(lv_event_t*) { ScreenLoadReplace(BookScreen::Create()); }

bool OnShelfVkKey(const char* key_name) {
    if (!key_name) return false;
    if (std::strcmp(key_name, "vk_home") == 0) {
        OnBack(nullptr);
        return true;
    }
    if (std::strcmp(key_name, "vk_prev") == 0) {
        if (s_shelf && lv_obj_get_scroll_y(s_shelf) > 0) {
            lv_obj_scroll_by(s_shelf, 0, -LV_VER_RES / 2, LV_ANIM_ON);
        } else {
            OnBack(nullptr);
        }
        return true;
    }
    if (std::strcmp(key_name, "vk_next") == 0) {
        if (s_shelf) lv_obj_scroll_by(s_shelf, 0, LV_VER_RES / 2, LV_ANIM_ON);
        return true;
    }
    return false;
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, lv_coord_t width,
                    const lv_font_t* font, lv_text_align_t align) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

void RenderShelfModel(const reader::weread::ui::IShelfModel& model) {
    if (!s_shelf) return;
    lv_obj_clean(s_shelf);
    const lv_font_t* font = fontpack_lv_font_ui();
    if (!font) font = LV_FONT_DEFAULT;

    if (model.BookCount() == 0) {
        MakeLabel(s_shelf, "书架暂时没有书", LV_PCT(100), font, LV_TEXT_ALIGN_CENTER);
        return;
    }

    const lv_coord_t content_width = LV_HOR_RES - UiSx(30) - 2 * kGridPad;
    const lv_coord_t card_width = (content_width - kGridGapX * (kColumns - 1)) / kColumns;
    const lv_coord_t cover_height = card_width * 4 / 3;
    const lv_coord_t card_height = cover_height + kCardInfoHeight;

    for (std::size_t i = 0; i < model.BookCount(); ++i) {
        const auto& book = model.BookAt(i);
        lv_obj_t* card = lv_obj_create(s_shelf);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, card_width, card_height);
        lv_obj_set_style_pad_all(card, UiSx(5), 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(0xA0A0A0), 0);
        lv_obj_set_style_radius(card, UiSx(4), 0);
        lv_obj_set_style_bg_color(card, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, UiSy(3), 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* cover = lv_obj_create(card);
        lv_obj_remove_style_all(cover);
        lv_obj_set_size(cover, LV_PCT(100), cover_height);
        lv_obj_set_style_bg_color(cover, lv_color_hex(0xEEEEEE), 0);
        lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cover, 1, 0);
        lv_obj_set_style_border_color(cover, lv_color_hex(0xCCCCCC), 0);
        lv_obj_clear_flag(cover, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(cover, LV_OBJ_FLAG_SCROLLABLE);
        const char* cover_text = book.title.empty() ? "微信读书" : book.title.c_str();
        MakeLabel(cover, cover_text, LV_PCT(100), font, LV_TEXT_ALIGN_CENTER);

        MakeLabel(card, book.title.empty() ? "（无书名）" : book.title.c_str(),
                  LV_PCT(100), font, LV_TEXT_ALIGN_CENTER);
        MakeLabel(card, book.author.empty() ? "作者未知" : book.author.c_str(),
                  LV_PCT(100), font, LV_TEXT_ALIGN_CENTER);

        auto* selection = new (std::nothrow) BookSelection{book.id, s_generation.load(std::memory_order_acquire)};
        if (selection) {
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            HapticAttachClick(card);
            lv_obj_add_event_cb(card, OnBookSelected, LV_EVENT_CLICKED, selection);
            lv_obj_add_event_cb(card, OnBookCardDeleted, LV_EVENT_DELETE, selection);
        }
    }
}

lv_obj_t* CreateShelfScreenUi(uint32_t generation) {
    const lv_font_t* title_font = fontpack_lv_font_get(30, 4);
    if (!title_font) title_font = LV_FONT_DEFAULT;
    const lv_font_t* body_font = fontpack_lv_font_ui();
    if (!body_font) body_font = LV_FONT_DEFAULT;

    lv_obj_t* root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, OnScreenDeleted, LV_EVENT_DELETE,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(generation)));

    const EpdStatusBar status = ScreenCreateStatusBar(root);
    if (status.status_label) lv_label_set_text(status.status_label, "微信读书");
    if (status.notification_label) lv_obj_add_flag(status.notification_label, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* content = lv_obj_create(root);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, LV_HOR_RES, LV_VER_RES - status.height);
    lv_obj_align(content, LV_ALIGN_TOP_MID, 0, status.height);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_left(content, UiSx(15), 0);
    lv_obj_set_style_pad_right(content, UiSx(15), 0);
    lv_obj_set_style_pad_top(content, UiSy(8), 0);
    lv_obj_set_style_pad_bottom(content, UiSy(8), 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, UiSy(6), 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* header = lv_obj_create(content);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), kHeaderHeight);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* title = MakeLabel(header, "我的书架", LV_PCT(45), title_font, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_flex_grow(title, 1);
    s_status = MakeLabel(header, "正在读取微信读书书架…", LV_PCT(55), body_font, LV_TEXT_ALIGN_RIGHT);

    s_shelf = lv_obj_create(content);
    lv_obj_remove_style_all(s_shelf);
    lv_obj_set_width(s_shelf, LV_PCT(100));
    lv_obj_set_flex_grow(s_shelf, 1);
    lv_obj_set_style_pad_all(s_shelf, kGridPad, 0);
    lv_obj_set_style_pad_row(s_shelf, kGridGapY, 0);
    lv_obj_set_style_pad_column(s_shelf, kGridGapX, 0);
    lv_obj_set_flex_flow(s_shelf, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s_shelf, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_shelf, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_shelf, LV_SCROLLBAR_MODE_ACTIVE);

    VkKeyScreenDesc keys{};
    keys.factory = BookScreen::Create;
    keys.on_key = OnShelfVkKey;
    VkKey_AttachScreen(root, "weread_shelf", keys);
    return root;
}

// -----------------------------------------------------------------------------
// Worker: blocking model/network work only. These functions run in FreeRTOS tasks.
// -----------------------------------------------------------------------------
void RunShelfWorker(std::unique_ptr<ShelfWorkerContext> context) {
    reader::weread::ui::ShelfLoadResult result = context->model->Load();
    if (result.status == reader::weread::ui::ShelfLoadStatus::kLoaded) {
        char status[72];
        std::snprintf(status, sizeof(status), "共 %u 本",
                      static_cast<unsigned>(context->model->BookCount()));
        result.message = status;
    }
    auto message = std::make_unique<UiMessage>();
    message->generation = context->generation;
    message->result = std::move(result);
    message->model = std::move(context->model);
    PostMessage(std::move(message));
}

void ShelfWorker(void* raw) {
    std::unique_ptr<ShelfWorkerContext> context(static_cast<ShelfWorkerContext*>(raw));
    const uint32_t generation = context->generation;
    RunShelfWorker(std::move(context));
    ESP_LOGI(TAG, "shelf worker stopped generation=%u stack_hwm=%u bytes",
             static_cast<unsigned>(generation),
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    s_worker_alive.store(false, std::memory_order_release);
    vTaskDelete(nullptr);
}

// -----------------------------------------------------------------------------
// Coordination: message ownership, thread handoff, and worker lifecycle.
// -----------------------------------------------------------------------------
void ApplyMessage(void* raw) {
    std::unique_ptr<UiMessage> message(static_cast<UiMessage*>(raw));
    if (!message || message->generation != s_generation.load(std::memory_order_acquire) || !s_status) return;
    if (message->result.status == reader::weread::ui::ShelfLoadStatus::kAuthenticationRequired) {
        OpenLoginScreen();
        return;
    }

    lv_label_set_text(s_status, message->result.message.c_str());
    if (message->result.status != reader::weread::ui::ShelfLoadStatus::kLoaded || !message->model) return;
    RenderShelfModel(*message->model);
}

void PostMessage(std::unique_ptr<UiMessage> message) {
    if (!ScreenLvAsync(ApplyMessage, message.get())) return;
    message.release();
}

void StartShelfWorker(uint32_t generation,
                      std::shared_ptr<reader::weread::ui::IShelfModel> model) {
    bool worker_expected = false;
    if (!s_worker_alive.compare_exchange_strong(worker_expected, true, std::memory_order_acq_rel)) {
        lv_label_set_text(s_status, "上一次书架请求仍在结束，请稍后返回重试");
        return;
    }
    auto context = std::make_unique<ShelfWorkerContext>();
    context->generation = generation;
    context->model = std::move(model);
    if (xTaskCreatePinnedToCore(ShelfWorker, "weread_shelf", 16 * 1024, context.get(),
                                tskIDLE_PRIORITY + 2, nullptr, 0) != pdPASS) {
        s_worker_alive.store(false, std::memory_order_release);
        lv_label_set_text(s_status, "无法启动书架读取任务，请返回后重试");
        return;
    }
    context.release();
}
}  // namespace

/** UI thread: create the default WeRead model, then delegate to the injectable overload. */
lv_obj_t* CreateWeReadShelfScreen() {
    return CreateWeReadShelfScreen(std::make_shared<reader::weread::ui::WeReadShelfModel>());
}

/** UI thread: build LVGL widgets and start a worker that loads the supplied model. */
lv_obj_t* CreateWeReadShelfScreen(std::shared_ptr<reader::weread::ui::IShelfModel> model) {
    const uint32_t generation = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    lv_obj_t* root = CreateShelfScreenUi(generation);
    if (model) {
        StartShelfWorker(generation, std::move(model));
    } else if (s_status) {
        lv_label_set_text(s_status, "书架数据源不可用");
    }
    return root;
}

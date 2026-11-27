#include "weread_shelf_screen.h"

#include "book_screen/book_screen.h"
#include "book_screen/weread/weread_login_screen.h"
#include "fontpack_lvgl.h"
#include "haptic_feedback.h"
#include "reader/weread_service.h"
#include "screen_common.h"
#include "ui_scale.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <lvgl.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
enum class MessageKind { kStatus, kShelf, kLoginRequired };
struct UiMessage {
    uint32_t generation = 0;
    MessageKind kind = MessageKind::kStatus;
    std::string text;
    std::vector<reader::weread::RemoteBook> books;
};

std::atomic<uint32_t> s_generation{0};
std::atomic<bool> s_worker_alive{false};
lv_obj_t* s_status = nullptr;
lv_obj_t* s_shelf = nullptr;

void OpenLoginScreen() {
    ScreenLoadReplace(CreateWeReadLoginScreen(CreateWeReadShelfScreen, BookScreen::Create));
}

void ApplyMessage(void* raw) {
    std::unique_ptr<UiMessage> message(static_cast<UiMessage*>(raw));
    if (!message || message->generation != s_generation.load(std::memory_order_acquire) || !s_status) return;
    if (message->kind == MessageKind::kLoginRequired) {
        OpenLoginScreen();
        return;
    }

    lv_label_set_text(s_status, message->text.c_str());
    if (message->kind != MessageKind::kShelf || !s_shelf) return;
    lv_obj_clean(s_shelf);
    const lv_font_t* font = fontpack_lv_font_ui();
    if (!font) font = LV_FONT_DEFAULT;
    for (const auto& book : message->books) {
        lv_obj_t* row = lv_obj_create(s_shelf);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(row, UiSy(12), 0);
        lv_obj_set_style_pad_hor(row, UiSx(8), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, UiSx(1), 0);
        lv_obj_set_style_border_color(row, lv_color_black(), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(row, UiSy(4), 0);
        lv_obj_remove_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

        lv_obj_t* title = lv_label_create(row);
        lv_label_set_text(title, book.title.empty() ? "（无书名）" : book.title.c_str());
        lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(title, LV_PCT(100));
        lv_obj_set_style_text_font(title, font, 0);
        lv_obj_set_style_text_color(title, lv_color_black(), 0);

        lv_obj_t* author = lv_label_create(row);
        lv_label_set_text(author, book.author.empty() ? "作者：未知" : book.author.c_str());
        lv_label_set_long_mode(author, LV_LABEL_LONG_DOT);
        lv_obj_set_width(author, LV_PCT(100));
        lv_obj_set_style_text_font(author, font, 0);
        lv_obj_set_style_text_color(author, lv_color_black(), 0);
    }
}

std::unique_ptr<UiMessage> MakeMessage(uint32_t generation, MessageKind kind, const char* text) {
    auto message = std::make_unique<UiMessage>();
    message->generation = generation;
    message->kind = kind;
    message->text = text ? text : "";
    return message;
}

void PostMessage(std::unique_ptr<UiMessage> message) {
    if (!ScreenLvAsync(ApplyMessage, message.get())) return;
    message.release();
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

void RunShelfWorker(uint32_t generation) {
    reader::weread::WeReadService service;
    std::vector<reader::weread::RemoteBook> books;
    reader::weread::Error error = reader::weread::Error::kNone;
    if (!service.SyncShelf(books, error)) {
        if (error == reader::weread::Error::kSessionExpired || error == reader::weread::Error::kLoginRequired) {
            PostMessage(MakeMessage(generation, MessageKind::kLoginRequired, nullptr));
        } else {
            PostMessage(MakeMessage(generation, MessageKind::kStatus, ErrorText(error)));
        }
        return;
    }

    char status[72];
    std::snprintf(status, sizeof(status), "书架读取成功，共 %u 本", static_cast<unsigned>(books.size()));
    auto message = MakeMessage(generation, MessageKind::kShelf, status);
    message->books = std::move(books);
    PostMessage(std::move(message));
}

void ShelfWorker(void* raw) {
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw));
    RunShelfWorker(generation);
    ESP_LOGI("WeReadTest", "shelf worker stopped generation=%u stack_hwm=%u bytes",
             static_cast<unsigned>(generation),
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    s_worker_alive.store(false, std::memory_order_release);
    vTaskDelete(nullptr);
}

void OnScreenDeleted(lv_event_t* event) {
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    uint32_t expected = generation;
    if (s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel)) {
        s_status = nullptr;
        s_shelf = nullptr;
    }
}

void OnBack(lv_event_t*) { ScreenLoadReplace(BookScreen::Create()); }

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, lv_coord_t width, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    return label;
}
}  // namespace

lv_obj_t* CreateWeReadShelfScreen() {
    const uint32_t generation = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    const lv_font_t* title_font = fontpack_lv_font_get(30, 4);
    if (!title_font) title_font = LV_FONT_DEFAULT;
    const lv_font_t* body_font = fontpack_lv_font_ui();
    if (!body_font) body_font = LV_FONT_DEFAULT;

    lv_obj_t* root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(root, UiSx(20), 0);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(root, UiSy(12), 0);
    lv_obj_add_event_cb(root, OnScreenDeleted, LV_EVENT_DELETE,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(generation)));

    lv_obj_t* header = lv_obj_create(root);
    lv_obj_remove_style_all(header);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, UiSy(54));
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* back = lv_button_create(header);
    lv_obj_set_size(back, UiSx(82), UiSy(46));
    lv_obj_set_style_bg_color(back, lv_color_black(), 0);
    lv_obj_set_style_radius(back, UiSx(6), 0);
    HapticAttachClick(back);
    lv_obj_add_event_cb(back, OnBack, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* back_label = MakeLabel(back, "返回", UiSx(70), body_font);
    lv_obj_center(back_label);

    lv_obj_t* title = MakeLabel(header, "微信读书测试书架", LV_HOR_RES - UiSx(140), title_font);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_flex_grow(title, 1);

    s_status = MakeLabel(root, "正在读取微信读书书架…", LV_PCT(100), body_font);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);

    s_shelf = lv_obj_create(root);
    lv_obj_remove_style_all(s_shelf);
    lv_obj_set_width(s_shelf, LV_PCT(100));
    lv_obj_set_flex_grow(s_shelf, 1);
    lv_obj_set_style_pad_hor(s_shelf, UiSx(4), 0);
    lv_obj_set_flex_flow(s_shelf, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_shelf, 0, 0);
    lv_obj_set_scrollbar_mode(s_shelf, LV_SCROLLBAR_MODE_ACTIVE);

    bool worker_expected = false;
    if (!s_worker_alive.compare_exchange_strong(worker_expected, true, std::memory_order_acq_rel)) {
        lv_label_set_text(s_status, "上一次书架请求仍在结束，请稍后返回重试");
    } else if (xTaskCreatePinnedToCore(ShelfWorker, "weread_shelf_test", 16 * 1024,
                                       reinterpret_cast<void*>(static_cast<uintptr_t>(generation)),
                                       tskIDLE_PRIORITY + 2, nullptr, 0) != pdPASS) {
        s_worker_alive.store(false, std::memory_order_release);
        lv_label_set_text(s_status, "无法启动书架读取任务，请返回后重试");
    }
    return root;
}

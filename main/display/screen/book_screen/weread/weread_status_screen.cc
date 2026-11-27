#include "weread_status_screen.h"

#include "book_screen/book_screen.h"
#include "book_screen/book_screen_priv.h"
#include "book_screen/shelf/book_bookshelf.h"
#include "weread_login_screen.h"
#include "weread_shelf_model.h"
#include "fontpack_lvgl.h"
#include "weread/weread_service.h"
#include "screen_common.h"
#include "ui_scale.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <cstdint>
#include <memory>

/** UI thread: create the shared shelf UI with the WeRead data model. */
lv_obj_t* CreateWeReadShelfScreen() {
    auto* screen = CreateBookshelfScreen(Book_State().shelf,
                                         std::make_shared<reader::weread::ui::WeReadShelfModel>(),
                                         "微信读书", [] {
        return CreateWeReadLoginScreen(CreateWeReadShelfScreen, BookScreen::Create);
    });
    Book_State().shelf.return_to_shelf = CreateWeReadShelfScreen;
    return screen;
}

namespace {
// 只有 UI 线程读写这两个变量。worker 只携带创建时的代次编号。
uintptr_t s_generation = 0;
lv_obj_t* s_screen = nullptr;

/** UI 队列消费结果时，仅允许仍显示的那一代状态页发起导航。 */
void Navigate(void* generation, bool logged_in) {
    if (reinterpret_cast<uintptr_t>(generation) != s_generation ||
        !s_screen || lv_screen_active() != s_screen) return;
    ScreenLoadReplace(logged_in ? CreateWeReadShelfScreen()
                                : CreateWeReadLoginScreen(CreateWeReadShelfScreen, BookScreen::Create));
}

/** 后台读取 SD 会话，把导航工作交回 UI 线程。 */
void CheckSessionWorker(void* generation) {
    bool logged_in;
    {
        reader::weread::WeReadService service;
        logged_in = service.IsLoggedIn();
    }
    auto callback = logged_in ? +[](void* id) { Navigate(id, true); }
                              : +[](void* id) { Navigate(id, false); };
    if (!ScreenLvAsync(callback, generation) && !ScreenLvAsyncUrgent(callback, generation))
        ESP_LOGW("WeRead", "failed to deliver session check result");
    vTaskDelete(nullptr);
}
}  // namespace

lv_obj_t* CreateWeReadStatusScreen() {
    auto* root = lv_obj_create(nullptr);
    s_screen = root;
    auto* generation = reinterpret_cast<void*>(++s_generation);
    lv_obj_add_event_cb(root, [](lv_event_t* e) {
        if (s_screen == lv_event_get_target(e)) s_screen = nullptr;
    }, LV_EVENT_DELETE, nullptr);

    ScreenCreateStatusBar(root);
    auto* label = lv_label_create(root);
    const auto* font = fontpack_lv_font_ui();
    if (font) lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, "正在检查登录状态…");
    lv_obj_center(label);

    auto* back = lv_button_create(root);
    lv_obj_align(back, LV_ALIGN_BOTTOM_MID, 0, -UiSy(20));
    auto* caption = lv_label_create(back);
    if (font) lv_obj_set_style_text_font(caption, font, 0);
    lv_label_set_text(caption, "返回");
    lv_obj_add_event_cb(back, [](lv_event_t*) { ScreenLoadReplace(BookScreen::Create()); },
                        LV_EVENT_CLICKED, nullptr);

    if (xTaskCreatePinnedToCore(CheckSessionWorker, "weread_status", 16 * 1024, generation,
                                tskIDLE_PRIORITY + 2, nullptr, 0) != pdPASS) {
        ESP_LOGW("WeRead", "failed to start session check");
        lv_label_set_text(label, "无法检查登录状态，请返回重试");
    }
    return root;
}

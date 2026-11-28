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

lv_obj_t* CreateWeReadShelfScreen();
lv_obj_t* CreateWeReadShelfScreenAfterLogin();
lv_obj_t* CreateWeReadOfflineShelfScreen();
lv_obj_t* CreateWeReadShelfScreenImpl(bool sync_on_open, bool offline_only);

namespace {
lv_obj_t* CreateWeReadInitialLoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadShelfScreenAfterLogin, BookScreen::Create,
                                   CreateWeReadOfflineShelfScreen);
}

lv_obj_t* CreateWeReadRefreshLoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadShelfScreenAfterLogin, CreateWeReadShelfScreen,
                                   CreateWeReadOfflineShelfScreen);
}

// 只有 UI 线程读写这两个变量。worker 只携带创建时的代次编号。
uintptr_t s_generation = 0;
lv_obj_t* s_screen = nullptr;

/** UI 队列消费结果时，仅允许仍显示的那一代状态页发起导航。 */
void Navigate(void* generation, bool can_enter_shelf) {
    if (reinterpret_cast<uintptr_t>(generation) != s_generation ||
        !s_screen || lv_screen_active() != s_screen) return;
    ScreenLoadReplace(can_enter_shelf ? CreateWeReadShelfScreen() : CreateWeReadInitialLoginScreen());
}

/** 后台读取本地会话和书架缓存；任一可用时先进入书架。 */
void CheckSessionWorker(void* generation) {
    bool can_enter_shelf = false;
    {
        reader::weread::WeReadService service;
        const bool has_session = service.IsLoggedIn();
        reader::weread::WeReadStore store;
        std::vector<reader::weread::RemoteBook> cached_shelf;
        bool cache_exists = false;
        const bool cache_ok = store.LoadShelf(cached_shelf, &cache_exists);
        can_enter_shelf = has_session || (cache_exists && cache_ok);
    }
    auto callback = can_enter_shelf ? +[](void* id) { Navigate(id, true); }
                                    : +[](void* id) { Navigate(id, false); };
    if (!ScreenLvAsync(callback, generation) && !ScreenLvAsyncUrgent(callback, generation))
        ESP_LOGW("WeRead", "failed to deliver session check result");
    vTaskDelete(nullptr);
}
}  // namespace

/** UI thread: build the common shelf UI with a cache-first WeRead data model. */
lv_obj_t* CreateWeReadShelfScreenImpl(bool sync_on_open, bool offline_only) {
    auto model = std::make_shared<reader::weread::ui::WeReadShelfModel>(sync_on_open, offline_only);
    auto* screen = CreateBookshelfScreen(Book_State().shelf, model, "微信读书",
                                         CreateWeReadInitialLoginScreen);
    Book_State().shelf.create_refresh_login_screen = CreateWeReadRefreshLoginScreen;
    Book_State().shelf.return_to_shelf = CreateWeReadShelfScreen;
    return screen;
}

lv_obj_t* CreateWeReadShelfScreen() { return CreateWeReadShelfScreenImpl(false, false); }
lv_obj_t* CreateWeReadShelfScreenAfterLogin() { return CreateWeReadShelfScreenImpl(true, false); }
lv_obj_t* CreateWeReadOfflineShelfScreen() { return CreateWeReadShelfScreenImpl(false, true); }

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

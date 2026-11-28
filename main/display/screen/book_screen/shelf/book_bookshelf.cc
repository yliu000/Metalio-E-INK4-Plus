#include "assets/lang_reader.h"
#include "epd_content_policy.h"
#include "epd_refresh.h"
#include "book_screen/shelf/book_bookshelf.h"
#include "book_screen/shelf/paged_shelf_model.h"
#include "book_screen/book_screen_priv.h"
#include "book_screen/cover/book_cover_cell.h"
#include "book_screen/cover/book_cover_geometry.h"
#include "book_screen/cover/book_cover_workers.h"
#include "book_screen/book_font_runtime.h"
#include "book_screen/book_geom.h"
#include "book_screen/reader/book_layout_debounce.h"
#include "book_screen/reader/book_reader_prefs.h"
#include "book_screen/shelf/book_shelf_ops.h"
#include "book_screen/book_text_util.h"
#include "book_screen/reader/book_toc_footer.h"
#include "book_screen/settings/book_ttf_panel.h"
#include "book_screen/book_vk.h"
#include "book_screen/book_nav.h"
#include "display_orient.h"
#include "book_screen/settings/book_settings_sheet.h"
#include "book_screen/settings/book_font_multi.h"

#include <lvgl.h>
#include <esp_timer.h>
#include "src/misc/cache/instance/lv_image_cache.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "assets/lang_config.h"
#include "SdCardManager.hpp"
#include "fontpack_lvgl.h"
#include "haptic_feedback.h"
#include "reader/reader.h"
#include "reader/book_library.h"
#include "screen_common.h"
#include "vk_key_handler.h"

namespace {
constexpr lv_coord_t kShelfBaseDepth=UiSx(12);
constexpr lv_coord_t kShelfBaseTop=UiSy(18);
static lv_coord_t ShelfSideInset() { return std::max<lv_coord_t>(kShelfBaseDepth,kShelfCoverCheckSize/2); }
static lv_coord_t ShelfColumnGap() { return std::max<lv_coord_t>(kShelfColGap,kShelfCoverCheckSize/2+UiSx(4)); }
static lv_coord_t ShelfBaseFrontHeight() {
    return Book_ItemFont()->line_height+UiSy(14);
}
// Native L8 image: LVGL owns its clipping, stacking and gray blending.
static std::vector<uint8_t> shelf_base_pixels;
static lv_image_dsc_t shelf_base_image{};
static void PrepareShelfBase(int width) {
    lv_image_cache_drop(&shelf_base_image);
    const int front=ShelfBaseFrontHeight(),height=kShelfBaseTop+front;
    shelf_base_pixels.assign(width*height,255);
    for(int y=0;y<height;++y) {
        const int shift=y<kShelfBaseTop?kShelfBaseDepth*(kShelfBaseTop-1-y)/std::max<int>(1,kShelfBaseTop-1):0;
        const int bottom=height-kShelfBaseTop;
        const int end_shift=y>=bottom?kShelfBaseDepth*(y-bottom)/std::max<int>(1,kShelfBaseTop-1):0;
        const int left=y<kShelfBaseTop?shift:0;
        const int face_right=width-kShelfBaseDepth-1+shift;
        for(int x=left;x<width-end_shift;++x)
            shelf_base_pixels[y*width+x]=x>face_right?0:(y<kShelfBaseTop?85:119);
    }
    shelf_base_image={};shelf_base_image.header.magic=LV_IMAGE_HEADER_MAGIC;
    shelf_base_image.header.cf=LV_COLOR_FORMAT_L8;
    shelf_base_image.header.w=width;shelf_base_image.header.h=height;
    shelf_base_image.header.stride=width;
    shelf_base_image.data_size=shelf_base_pixels.size();shelf_base_image.data=shelf_base_pixels.data();
}
static void CreateShelfBase(lv_obj_t* row,int cover_h) {
    auto* base=lv_image_create(row);lv_image_set_src(base,&shelf_base_image);
    EpdSetContentRole(base,EpdContentRole::Shelf);
    lv_obj_set_pos(base,0,cover_h+UiSy(6)-kShelfBaseTop);
    lv_obj_clear_flag(base,LV_OBJ_FLAG_CLICKABLE);
}

} // namespace

lv_coord_t ShelfBookWidth() {
    return (Book_ContentWidth()-2*ShelfSideInset()-ShelfColumnGap()*(kShelfCols-1))/kShelfCols;
}

void RenderBookshelfPage(ShelfUiState& shelf) {
    if (shelf.list_body == nullptr) {
        return;
    }
    CancelListCoverFill();

    if (!EnsureShelfDirectoryPage() || shelf.directory_failed) {
        if (shelf.directory_loading && !Book_Models().shelf.entries.empty() &&
            esp_timer_get_time() - shelf.directory_requested_us < 180000) return;
        lv_obj_clean(shelf.list_body);
        shelf.shelf_covers.clear();
        const char* message = shelf.directory_failed
                                  ? (shelf.directory_error.empty() ? Lang::Strings::DIRECTORY_READ_FAILED
                                                                   : shelf.directory_error.c_str())
                                  : Lang::Strings::BOOK_LOADING;
        Book_ShowMessage(shelf.list_body, message, Book_ListFont());
        return;
    }
    if (shelf.shelf_view == kBookReaderShelfViewList) {
        RenderBookshelfListPage();
        return;
    }

    lv_obj_set_style_layout(shelf.list_body, LV_LAYOUT_FLEX, 0);
    lv_obj_set_flex_flow(shelf.list_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(shelf.list_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(shelf.list_body, kShelfRowGap, 0);
    lv_obj_set_style_pad_column(shelf.list_body, kShelfColGap, 0);

    Book_ClampListPage();
    lv_obj_clean(shelf.list_body);
    shelf.shelf_covers.clear();
    Book_DisableScroll(shelf.list_body);

    if (Book_Models().shelf.entries.empty()) {
        lv_obj_set_flex_flow(shelf.list_body, LV_FLEX_FLOW_COLUMN);
        if (Book_Models().shelf.model && Book_Models().shelf.model->Capabilities().requires_sd) {
            char tip[160];
            std::snprintf(tip, sizeof(tip), Lang::Strings::BOOK_EMPTY_SHELF_FMT,
                          SdUserPath(reader::kDefaultBooksDir));
            Book_ShowMessage(shelf.list_body, tip, Book_ListFont());
        } else {
            Book_ShowMessage(shelf.list_body,
                             shelf.shelf_status_message.empty() ? Lang::Strings::COMMON_EMPTY
                                                                : shelf.shelf_status_message.c_str(),
                             Book_ListFont());
        }
        if (shelf.list_footer != nullptr) {
            lv_label_set_text(shelf.list_footer, "1/1");
        }
        RefreshShelfFooterMode();
        return;
    }

    const lv_coord_t content_w = Book_ContentWidth();
    const lv_coord_t cell_w = ShelfBookWidth();
    const lv_coord_t cover_h =
        shelf.shelf_cover_h > 0 ? shelf.shelf_cover_h : (cell_w * 4 / 3);

    const int start = 0;
    const int end = std::min(start + shelf.list_page_size, static_cast<int>(Book_Models().shelf.entries.size()));
    const lv_coord_t front_h=ShelfBaseFrontHeight();
    PrepareShelfBase(content_w);
    for(int row_start=start;row_start<end;row_start+=kShelfCols) {
        auto* row=lv_obj_create(shelf.list_body);lv_obj_remove_style_all(row);
        lv_obj_set_size(row,content_w,cover_h+front_h+UiSy(6)+kShelfCoverCheckSize/2);
        Book_DisableScroll(row);lv_obj_clear_flag(row,LV_OBJ_FLAG_CLICKABLE);
        CreateShelfBase(row,cover_h+kShelfCoverCheckSize/2);
        for(int col=0;col<kShelfCols && row_start+col<end;++col) {
            const int i=row_start+col;
            const auto& entry = Book_Models().shelf.entries[static_cast<size_t>(i)];
            const bool directory = entry.kind == reader::book_screen::ShelfEntry::Kind::kFolder;
            BookCoverCellOptions cover_options;
            cover_options.directory = directory;
            const auto capabilities = Book_Models().shelf.model
                                          ? Book_Models().shelf.model->Capabilities()
                                          : reader::book_screen::ShelfCapabilities{};
            cover_options.long_press_delete = capabilities.multi_select;
            cover_options.show_title = true;
            cover_options.show_selection = shelf.shelf_multi;
            cover_options.selected = ShelfItemSelected(i);
            cover_options.click_handler = directory ? OnShelfFolderClicked : OnBookRowClicked;
            cover_options.long_press_handler = OnBookRowLongPressed;
            cover_options.request_model_cover = [](std::shared_ptr<reader::book_screen::IBookModel> book,
                                                   int max_w, int max_h, lv_obj_t* host,
                                                   reader::RasterImage* slot, void*) {
                // A remote model may expose its future cache path before it has
                // downloaded the book. Prefer its cover loader when it has a URL;
                // only local books should extract covers from the EPUB on disk.
                if (book && book->Metadata().cover_url.empty() &&
                    !book->Metadata().local_path.empty()) {
                    const auto& metadata = book->Metadata();
                    reader::BookInfo info;
                    info.path = metadata.local_path;
                    info.title = metadata.title;
                    info.author = metadata.author;
                    info.format = metadata.format;
                    info.file_size = metadata.file_size;
                    info.mtime = metadata.modified_at;
                    EnqueueListCoverFill(info, max_w, max_h, host, slot);
                    return;
                }
                EnqueueModelCoverFill(std::move(book), max_w, max_h, host, slot);
            };
            lv_obj_t* cell = nullptr;
            if (directory || !entry.book) {
                reader::BookInfo info;
                info.path = entry.id;
                info.title = entry.title;
                cover_options.request_model_cover = nullptr;
                cell = CreateBookCoverCell(row, info, i, cell_w, cover_h,
                                           shelf.shelf_covers, cover_options);
            } else {
                cell = CreateBookCoverCell(row, entry.book, i, cell_w, cover_h,
                                           shelf.shelf_covers, cover_options);
            }
            lv_obj_set_style_layout(cell,LV_LAYOUT_NONE,0);
            // The whole circle must lie inside the cell's native clip/hit bounds.
            const lv_coord_t circle_inset=kShelfCoverCheckSize/2;
            lv_obj_set_size(cell,cell_w+circle_inset,cover_h+front_h+UiSy(6)+circle_inset);
            lv_obj_set_pos(cell,ShelfSideInset()+col*(cell_w+ShelfColumnGap()),0);
            auto* cover=lv_obj_get_child(cell,0);lv_obj_set_pos(cover,0,circle_inset);
            auto* title=lv_obj_get_child(cell,1);
            lv_obj_set_height(title,Book_ItemFont()->line_height);
            lv_obj_set_pos(title,0,circle_inset+cover_h+UiSy(6)+(front_h-Book_ItemFont()->line_height)/2);
        }
    }

    if (shelf.list_footer != nullptr) {
        char foot[48];
        std::snprintf(foot, sizeof(foot), "%d/%d", shelf.list_page + 1, Book_ListPageCount());
        lv_label_set_text(shelf.list_footer, foot);
    }
    RefreshShelfFooterMode();
    EpdAfterNextSubmit(ScheduleListCoverFill);
}

lv_obj_t* CreateBookshelfScreen(ShelfUiState& shelf,
                                std::shared_ptr<reader::book_screen::IShelfModel> model,
                                const char* title, lv_obj_t* (*create_login_screen)()) {
    CancelShelfDirectory();
    Book_Models().shelf.model = std::move(model);
    shelf.shelf_multi = false;
    shelf.shelf_selected.clear();
    shelf.shelf_suppress_click_until_us = 0;
    shelf.shelf_suppress_click_idx = -1;
    shelf.multi_bar = nullptr;
    shelf.back_root = BookUiState::NavRoot::kShelf;
    CancelListCoverFill();
    shelf.recent_covers.clear();
    shelf.shelf_covers.clear();
    ScreenPaintCoalesceReset(&s_shelf_check_paint);

    ScreenSetIsHome(false);

    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, Book_ListFont(), 0);
    lv_obj_set_style_text_color(scr, lv_color_black(), 0);
    shelf.list_scr = scr;
    lv_obj_add_event_cb(
        scr,
        [](lv_event_t* e) {
            auto& shelf_state = *static_cast<ShelfUiState*>(lv_event_get_user_data(e));
            const auto* tgt = static_cast<lv_obj_t*>(lv_event_get_target(e));
            if (shelf_state.list_scr == tgt) {
                CancelShelfDirectory();
                Book_Models().shelf.model = nullptr;
                CancelListCoverFill();
                shelf_state.create_login_screen = nullptr;
                shelf_state.list_scr = nullptr;
                shelf_state.list_body = nullptr;
                shelf_state.list_footer = nullptr;
                shelf_state.multi_bar = nullptr;
                shelf_state.shelf_title_lbl = nullptr;
                shelf_state.shelf_view_cover_btn = nullptr;
                shelf_state.shelf_view_list_btn = nullptr;
                shelf_state.shelf_refresh_btn = nullptr;
                shelf_state.create_refresh_login_screen = nullptr;
                shelf_state.shelf_multi = false;
                shelf_state.shelf_selected.clear();
                ScreenPaintCoalesceReset(&s_shelf_check_paint);
                shelf_state.recent_covers.clear();
                shelf_state.shelf_covers.clear();
                Book_Models().shelf.entries.clear();
            }
        },
        LV_EVENT_DELETE, &shelf);

    EpdStatusBar status = ScreenCreateStatusBar(scr);
    if (status.status_label) {
        // 标题改在内容区「我的书架」行；状态栏留给多选计数
        lv_label_set_text(status.status_label, "");
    }
    if (status.notification_label) {
        lv_obj_add_flag(status.notification_label, LV_OBJ_FLAG_HIDDEN);
    }

    BookReaderPrefsEnsureLoaded();
    const auto capabilities = Book_Models().shelf.model
                                  ? Book_Models().shelf.model->Capabilities()
                                  : reader::book_screen::ShelfCapabilities{};
    shelf.shelf_view = capabilities.list_view ? BookReaderPrefsShelfView() : kBookReaderShelfViewCover;
    shelf.create_login_screen = create_login_screen;
    shelf.create_refresh_login_screen = nullptr;
    shelf.directory_refreshing = false;
    shelf.shelf_status_message.clear();
    shelf.return_to_shelf = nullptr;
    shelf.display_title = title ? title : Lang::Strings::BOOK_SHELF_TITLE;
    if (capabilities.requires_sd && (shelf.shelf_dir.empty() || shelf.shelf_dir.rfind(reader::kDefaultBooksDir, 0) != 0)) {
        shelf.shelf_dir = reader::kDefaultBooksDir;
    }
    Book_Models().shelf.entries.clear();
    shelf.shelf_title_lbl = nullptr;
    shelf.shelf_view_cover_btn = nullptr;
    shelf.shelf_view_list_btn = nullptr;
    shelf.shelf_refresh_btn = nullptr;

    const lv_coord_t body_h = LV_VER_RES - status.height - kFooterH;
    if (shelf.list_page < 0) {
        shelf.list_page = 0;
    }

    lv_obj_t* body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_HOR_RES, body_h);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, status.height);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(body, kListPad, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(body, kShelfHeaderGap, 0);
    Book_DisableScroll(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_CLICKABLE);

    // 标题行：左「我的书架」/当前文件夹，右封面|列表切换
    lv_obj_t* header = lv_obj_create(body);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, Book_ContentWidth(), kShelfHeaderH);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    Book_DisableScroll(header);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* title_lbl = lv_label_create(header);
    const lv_font_t* title_font = fontpack_lv_font_get(30, 4); // 加粗
    if (title_font == nullptr) {
        title_font = Book_ListFont();
    }
    lv_obj_set_style_text_font(title_lbl, title_font, 0);
    lv_obj_set_style_text_color(title_lbl, lv_color_black(), 0);
    lv_obj_set_flex_grow(title_lbl, 1);
    lv_obj_clear_flag(title_lbl, LV_OBJ_FLAG_CLICKABLE);
    shelf.shelf_title_lbl = title_lbl;

    lv_obj_t* toggle = lv_obj_create(header);
    lv_obj_remove_style_all(toggle);
    lv_obj_set_height(toggle, kShelfViewToggleH);
    lv_obj_set_width(toggle, LV_SIZE_CONTENT);
    lv_obj_set_style_border_width(toggle, 2, 0);
    lv_obj_set_style_border_color(toggle, lv_color_black(), 0);
    lv_obj_set_style_radius(toggle, 4, 0);
    lv_obj_set_flex_flow(toggle, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(toggle, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    Book_DisableScroll(toggle);
    lv_obj_clear_flag(toggle, LV_OBJ_FLAG_CLICKABLE);

    auto make_view_btn = [&](const char* text, lv_event_cb_t cb) {
        lv_obj_t* btn = lv_obj_create(toggle);
        lv_obj_remove_style_all(btn);
        lv_obj_set_size(btn, kShelfViewBtnW, kShelfViewBtnH);
        lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        Book_DisableScroll(btn);
        HapticAttachClick(btn);
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, text);
        lv_obj_set_style_text_font(lbl, Book_ItemFont(), 0);
        lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
        lv_obj_center(lbl);
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
        return btn;
    };
    shelf.shelf_view_cover_btn = make_view_btn(Lang::Strings::BOOK_VIEW_COVER, OnShelfViewCoverClicked);
    shelf.shelf_view_list_btn = make_view_btn(Lang::Strings::BOOK_VIEW_LIST, OnShelfViewListClicked);
    // 中间竖线
    lv_obj_t* sep = lv_obj_create(toggle);
    lv_obj_remove_style_all(sep);
    lv_obj_set_size(sep, 1, 20);
    lv_obj_set_style_bg_color(sep, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_to_index(sep, 1);
    if (!capabilities.list_view) lv_obj_add_flag(toggle, LV_OBJ_FLAG_HIDDEN);

    if (capabilities.refresh) {
        lv_obj_t* refresh = lv_button_create(header);
        lv_obj_set_size(refresh, kShelfRefreshBtnW, kShelfViewBtnH);
        lv_obj_set_style_bg_color(refresh, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(refresh, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(refresh, 4, 0);
        HapticAttachClick(refresh);
        lv_obj_add_event_cb(refresh, OnShelfRefreshClicked, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* label = lv_label_create(refresh);
        lv_label_set_text(label, "刷新");
        lv_obj_set_style_text_font(label, Book_ItemFont(), 0);
        lv_obj_set_style_text_color(label, lv_color_white(), 0);
        lv_obj_center(label);
        shelf.shelf_refresh_btn = refresh;
    }

    lv_obj_t* list_body = lv_obj_create(body);
    lv_obj_remove_style_all(list_body);
    lv_obj_set_width(list_body, Book_ContentWidth());
    lv_obj_set_flex_grow(list_body, 1);
    lv_obj_set_flex_flow(list_body, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(list_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(list_body, kShelfRowGap, 0);
    lv_obj_set_style_pad_column(list_body, kShelfColGap, 0);
    Book_DisableScroll(list_body);
    shelf.list_body = list_body;

    // 底栏槽：页码与多选共用，不改书籍区高度
    lv_obj_t* foot = lv_obj_create(scr);
    lv_obj_remove_style_all(foot);
    lv_obj_set_size(foot, LV_HOR_RES, kFooterH);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(foot, LV_OPA_TRANSP, 0);
    Book_DisableScroll(foot);
    lv_obj_clear_flag(foot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* page_lbl = lv_label_create(foot);
    lv_obj_set_width(page_lbl, LV_HOR_RES - 16);
    lv_obj_set_style_text_align(page_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(page_lbl, Book_ItemFont(), 0);
    lv_obj_set_style_text_color(page_lbl, lv_color_black(), 0);
    lv_label_set_text(page_lbl, "1/1");
    lv_obj_align(page_lbl, LV_ALIGN_CENTER, 0, 0);
    Book_DisableScroll(page_lbl);
    shelf.list_footer = page_lbl;

    shelf.multi_bar = lv_obj_create(foot);
    lv_obj_remove_style_all(shelf.multi_bar);
    lv_obj_set_width(shelf.multi_bar, lv_pct(100));
    lv_obj_set_height(shelf.multi_bar, kShelfMultiBtnH);
    lv_obj_set_style_bg_opa(shelf.multi_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(shelf.multi_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(shelf.multi_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(shelf.multi_bar, 10, 0);
    lv_obj_align(shelf.multi_bar, LV_ALIGN_CENTER, 0, 0);
    Book_DisableScroll(shelf.multi_bar);
    lv_obj_clear_flag(shelf.multi_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(shelf.multi_bar, LV_OBJ_FLAG_HIDDEN);

    auto make_multi_action = [](lv_obj_t* parent, const char* text, lv_event_cb_t cb) {
        lv_obj_t* btn = lv_obj_create(parent);
        lv_obj_remove_style_all(btn);
        lv_obj_set_height(btn, kShelfMultiBtnH);
        lv_obj_set_width(btn, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_hor(btn, 4, 0);
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        Book_DisableScroll(btn);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(btn);
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);

        lv_obj_t* text_wrap = lv_obj_create(btn);
        lv_obj_remove_style_all(text_wrap);
        lv_obj_set_size(text_wrap, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_border_side(text_wrap, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(text_wrap, kShelfUnderlineH, 0);
        lv_obj_set_style_border_color(text_wrap, lv_color_black(), 0);
        lv_obj_set_style_pad_bottom(text_wrap, 2, 0);
        lv_obj_set_style_pad_hor(text_wrap, kShelfUnderlinePadHor, 0);
        lv_obj_set_style_bg_opa(text_wrap, LV_OPA_TRANSP, 0);
        Book_DisableScroll(text_wrap);
        lv_obj_clear_flag(text_wrap, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* lbl = lv_label_create(text_wrap);
        lv_label_set_text(lbl, text);
        lv_obj_set_style_text_font(lbl, Book_ItemFont(), 0);
        lv_obj_set_style_text_color(lbl, lv_color_black(), 0);
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
        return btn;
    };
    auto make_multi_dot = [](lv_obj_t* parent) {
        lv_obj_t* dot = lv_obj_create(parent);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, kShelfMultiDotSize, kShelfMultiDotSize);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        Book_DisableScroll(dot);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        return dot;
    };
    make_multi_action(shelf.multi_bar, Lang::Strings::COMMON_CANCEL, OnShelfMultiCancel);
    make_multi_dot(shelf.multi_bar);
    make_multi_action(shelf.multi_bar, Lang::Strings::COMMON_SELECT_ALL, OnShelfMultiSelectAll);
    make_multi_dot(shelf.multi_bar);
    make_multi_action(shelf.multi_bar, Lang::Strings::COMMON_REMOVE, OnShelfMultiRemove);

    // 标题行以下可用高度：封面 3×3 / 列表行数共用
    shelf.shelf_content_h = body_h - kListPad * 2 - kShelfHeaderH - kShelfHeaderGap;
    if (shelf.shelf_content_h < 72) {
        shelf.shelf_content_h = 72;
    }

    if (capabilities.list_view && shelf.shelf_view == kBookReaderShelfViewList) {
        ApplyShelfListPageSize();
        ReloadShelfDirListing();
    } else {
        shelf.list_page_size = kShelfCols * kShelfRows;
    }
    RefreshShelfViewToggleUi();
    UpdateShelfTitleLabel();

    const lv_coord_t cell_w = ShelfBookWidth();
    const lv_coord_t title_h = ShelfBaseFrontHeight()+UiSy(6)+kShelfCoverCheckSize/2;
    const lv_coord_t usable = shelf.shelf_content_h;
    const lv_coord_t cell_budget =
        (usable - kShelfRowGap * (kShelfRows - 1)) / kShelfRows;
    lv_coord_t cover_h = cell_budget - title_h;
    const lv_coord_t cover_max = cell_w * 7 / 5;
    if (cover_h > cover_max) {
        cover_h = cover_max;
    }
    if (cover_h < 72) {
        cover_h = 72;
    }
    shelf.shelf_cover_h = cover_h;

    if (capabilities.requires_sd && !SdCardManager::GetInstance().IsMounted()) {
        Book_ShowMessage(list_body, Lang::Strings::BOOK_NO_SD, Book_ListFont());
        VkKey_AttachScreen(scr, kScreenBookshelf, BookAiLongPressDesc(CreateBookshelfScreen));
        return scr;
    }

    // 当前目录按页加载，不依赖递归书库快照。
    ReloadShelfDirListing();
    RenderBookshelfPage(shelf);

    VkKey_AttachScreen(scr, kScreenBookshelf, BookAiLongPressDesc(CreateBookshelfScreen));
    return scr;
}

lv_obj_t* CreateBookshelfScreen(ShelfUiState& shelf, IPagedShelfModel& model) {
    std::shared_ptr<reader::book_screen::IShelfModel> non_owning(
        &model, [](reader::book_screen::IShelfModel*) {});
    return CreateBookshelfScreen(shelf, std::move(non_owning), nullptr);
}


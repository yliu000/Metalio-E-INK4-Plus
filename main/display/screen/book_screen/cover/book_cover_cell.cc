#include "book_screen/cover/book_cover_geometry.h"
#include "epd_content_policy.h"
#include "book_screen/cover/book_cover_cell.h"
#include "book_screen/cover/book_cover_style.h"
#include "book_screen/book_font_runtime.h"
#include "book_screen/book_text_util.h"

#include <lvgl.h>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include <utility>

#include "haptic_feedback.h"
#include "reader/reader.h"
#include "reader/list_thumbnail_cache.h"
#include "assets/lang_config.h"

lv_obj_t* CreateCoverSlot(lv_obj_t* parent, const reader::BookInfo& info, lv_coord_t w, lv_coord_t h,
                          reader::RasterImage* cover_out, bool* need_embed_fill, bool directory) {
    if (need_embed_fill != nullptr) {
        *need_embed_fill = false;
    }
    lv_obj_t* host = lv_obj_create(parent);
    lv_obj_remove_style_all(host);
    lv_obj_set_size(host, w, h);
    lv_obj_set_style_pad_all(host, kCoverFrameBorder, 0);
    lv_obj_set_style_bg_color(host, lv_color_hex(0xF0F0F0), 0);
    lv_obj_set_style_bg_opa(host, LV_OPA_COVER, 0);
    StyleBookCoverFrame(host);
    lv_obj_clear_flag(host, LV_OBJ_FLAG_CLICKABLE);
    Book_DisableScroll(host);

    if (cover_out != nullptr) cover_out->Reset();
    lv_obj_t* img = lv_image_create(host);
    EpdSetContentRole(img,EpdContentRole::Cover);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* ph_lbl = lv_label_create(host);
    lv_label_set_text(ph_lbl, directory ? Lang::Strings::BOOK_FOLDER : reader::FormatLabel(info.format));
    lv_obj_set_style_text_font(ph_lbl, Book_ListFont(), 0);
    lv_obj_set_style_text_color(ph_lbl, lv_color_black(), 0);
    if (directory) {
        lv_obj_set_width(ph_lbl, std::max<int>(1, w - 2 * (kCoverSpineInset + kCoverFrameBorder + 8)));
        lv_label_set_long_mode(ph_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(ph_lbl, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_center(ph_lbl);
    lv_obj_clear_flag(ph_lbl, LV_OBJ_FLAG_CLICKABLE);
    bool cached = false;
    if (!directory && cover_out) {
        cached = reader::GetListThumbnail(info.path.c_str(), CoverFrameInner(w), CoverFrameInner(h),
            info.file_size, info.mtime, *cover_out);
        if (cached) {
            lv_image_set_src(img, &cover_out->dsc);
            lv_obj_center(img);
            lv_obj_remove_flag(img, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ph_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (need_embed_fill) *need_embed_fill=!directory && !cached && cover_out && !info.path.empty() &&
        !reader::ListThumbnailUnavailable(info.path.c_str(), info.file_size, info.mtime);
    return host;
}

// 书架 / 最近阅读：封面 + 可选书名
lv_obj_t* CreateBookCoverCell(lv_obj_t* parent, const reader::BookInfo& info, int index,
                              lv_coord_t cell_w, lv_coord_t cover_h,
                              std::vector<std::unique_ptr<reader::RasterImage>>& cover_store,
                              const BookCoverCellOptions& options) {
    const bool directory = options.directory;
    lv_obj_t* cell = lv_obj_create(parent);
    lv_obj_remove_style_all(cell);
    lv_obj_set_width(cell, cell_w);
    lv_obj_set_height(cell, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cell, options.show_title ? options.title_gap : 0, 0);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    Book_DisableScroll(cell);
    lv_obj_set_user_data(cell, reinterpret_cast<void*>(static_cast<intptr_t>(index)));
    HapticAttachClick(cell);
    if (options.click_handler != nullptr) {
        lv_obj_add_event_cb(cell, options.click_handler, LV_EVENT_CLICKED,
                            options.event_user_data ? options.event_user_data
                                                    : reinterpret_cast<void*>(static_cast<intptr_t>(index)));
    }
    if (options.long_press_delete && options.long_press_handler != nullptr) {
        lv_obj_add_event_cb(cell, options.long_press_handler, LV_EVENT_LONG_PRESSED,
                            options.event_user_data ? options.event_user_data
                                                    : reinterpret_cast<void*>(static_cast<intptr_t>(index)));
    }

    auto cover = std::make_unique<reader::RasterImage>();
    bool need_embed_fill = false;
    lv_obj_t* host =
        CreateCoverSlot(cell, info, cell_w, cover_h, cover.get(), &need_embed_fill, directory);
    cover_store.push_back(std::move(cover));
    if (!directory && options.book_model && options.request_model_cover) {
        options.request_model_cover(options.book_model, CoverFrameInner(cell_w), CoverFrameInner(cover_h),
                                    host, cover_store.back().get(), options.request_user_data);
    } else if (!directory && (need_embed_fill || options.request_even_if_cached) && options.request_cover) {
        options.request_cover(info, CoverFrameInner(cell_w), CoverFrameInner(cover_h), host,
                              cover_store.back().get(), options.request_user_data);
    }

    const int pct_x10 = !directory && options.show_progress ? options.progress_x10 : -1;
    if (pct_x10 >= 0) {
        lv_obj_t* badge = Book_CreateProgressPctBadge(host, pct_x10);
        if (badge != nullptr) {
            // 相对书脊第二条竖线内侧再留空（外框 + 书脊 inset + 线宽 + 间隙）
            const lv_coord_t left =
                kCoverSpineInset + kCoverFrameBorder + 4;
            lv_obj_align(badge, LV_ALIGN_TOP_LEFT, left, 8);
        }
    }


    if (options.show_title) {
        const lv_font_t* item_font = Book_ItemFont();
        lv_obj_t* title = lv_label_create(cell);
        lv_obj_set_width(title, cell_w);
        lv_obj_set_style_text_font(title, item_font, 0);
        lv_obj_set_style_text_color(title, lv_color_black(), 0);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        const std::string clipped = TruncateTextToWidth(info.title, item_font, cell_w);
        lv_label_set_text(title, clipped.c_str());
        lv_obj_clear_flag(title, LV_OBJ_FLAG_CLICKABLE);
    }
    if (options.long_press_delete && options.show_selection) {
        lv_obj_t* check = lv_obj_create(cell);
        lv_obj_remove_style_all(check);
        lv_obj_set_size(check, kShelfCoverCheckSize, kShelfCoverCheckSize);
        lv_obj_set_style_bg_color(check, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(check, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(check, lv_color_black(), 0);
        lv_obj_set_style_border_width(check, 2, 0);
        lv_obj_set_style_radius(check, LV_RADIUS_CIRCLE, 0);
        lv_obj_add_flag(check,LV_OBJ_FLAG_FLOATING);
        lv_obj_add_flag(check,LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(check,LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_pos(check,cell_w-kShelfCoverCheckSize/2,0);
        Book_DisableScroll(check);

        if (options.selected) {
            lv_obj_t* mark = lv_label_create(check);
            lv_label_set_text(mark, "√");
            lv_obj_set_style_text_font(mark, Book_ItemFont(), 0);
            lv_obj_set_style_text_color(mark, lv_color_black(), 0);
            lv_obj_center(mark);
            lv_obj_clear_flag(mark, LV_OBJ_FLAG_CLICKABLE);
        }
    }

    return cell;
}

lv_obj_t* CreateBookCoverCell(lv_obj_t* parent,
                              std::shared_ptr<reader::book_screen::IBookModel> model, int index,
                              lv_coord_t cell_w, lv_coord_t cover_h,
                              std::vector<std::unique_ptr<reader::RasterImage>>& cover_store,
                              BookCoverCellOptions options) {
    if (!model) return nullptr;
    const auto& metadata = model->Metadata();
    reader::BookInfo info;
    info.path = metadata.local_path;
    info.title = metadata.title;
    info.author = metadata.author;
    info.format = metadata.format;
    options.book_model = std::move(model);
    return CreateBookCoverCell(parent, info, index, cell_w, cover_h, cover_store, options);
}


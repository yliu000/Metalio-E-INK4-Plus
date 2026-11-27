#pragma once

#include <memory>
#include <vector>

#include <lvgl.h>

#include "reader/reader_types.h"
#include "book_screen/book_models.h"

struct BookCoverCellOptions {
    bool directory = false;
    bool long_press_delete = false;
    bool show_title = true;
    bool show_selection = false;
    bool selected = false;
    bool show_progress = false;
    bool request_even_if_cached = false;
    int progress_x10 = -1;
    lv_coord_t title_gap = 0;
    lv_event_cb_t click_handler = nullptr;
    lv_event_cb_t long_press_handler = nullptr;
    void* event_user_data = nullptr;
    void (*request_cover)(const reader::BookInfo&, int, int, lv_obj_t*, reader::RasterImage*, void*) = nullptr;
    std::shared_ptr<reader::book_screen::IBookModel> book_model;
    void (*request_model_cover)(std::shared_ptr<reader::book_screen::IBookModel>, int, int,
                                lv_obj_t*, reader::RasterImage*, void*) = nullptr;
    void* request_user_data = nullptr;
};

/** @brief 创建封面占位槽并标记后台加载请求 */
lv_obj_t* CreateCoverSlot(lv_obj_t* parent, const reader::BookInfo& info, lv_coord_t w, lv_coord_t h,
                          reader::RasterImage* cover_out, bool* need_embed_fill, bool directory = false);
/** @brief 创建带标题的封面格子 */
lv_obj_t* CreateBookCoverCell(lv_obj_t* parent, const reader::BookInfo& info, int index,
                              lv_coord_t cell_w, lv_coord_t cover_h,
                              std::vector<std::unique_ptr<reader::RasterImage>>& cover_store,
                              const BookCoverCellOptions& options);
/** @brief 创建由抽象 IBookModel 提供元数据和封面的封面格。 */
lv_obj_t* CreateBookCoverCell(lv_obj_t* parent,
                              std::shared_ptr<reader::book_screen::IBookModel> model, int index,
                              lv_coord_t cell_w, lv_coord_t cover_h,
                              std::vector<std::unique_ptr<reader::RasterImage>>& cover_store,
                              BookCoverCellOptions options);

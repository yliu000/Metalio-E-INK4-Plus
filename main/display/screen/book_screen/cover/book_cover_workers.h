#pragma once

#include <lvgl.h>
#include <memory>

#include "reader/reader_types.h"
#include "book_screen/book_models.h"

/** @brief 将可见项属性及可选封面请求入队；slot 为空时只读取属性，由后台准备后提交 UI */
void EnqueueListCoverFill(const reader::BookInfo& info, int max_w, int max_h, lv_obj_t* host,
                          reader::RasterImage* slot);
/** @brief 将抽象 BookModel 封面请求排入同一串行 worker；只能从 UI 线程调用。 */
void EnqueueModelCoverFill(std::shared_ptr<reader::book_screen::IBookModel> model,
                           int max_w, int max_h, lv_obj_t* host, reader::RasterImage* slot);
/** @brief 以单个 worker 处理当前页，保留最新待处理页且逐图等待 UI 回收 */
void ScheduleListCoverFill();

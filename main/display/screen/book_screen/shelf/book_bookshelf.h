#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <lvgl.h>

#include "reader/reader.h"
#include "book_screen/cover/book_cover_geometry.h"

// 源值对齐 397 book_screen；经 UiSx/UiSy 同比例到 470
constexpr lv_coord_t kShelfMultiBtnH = UiSy(36);     // 底栏多选行（与页码同槽，不挤书籍）
constexpr lv_coord_t kShelfUnderlineH = 2;
constexpr lv_coord_t kShelfUnderlinePadHor = UiSx(5);
constexpr lv_coord_t kShelfMultiDotSize = UiSx(6);
constexpr lv_coord_t kShelfCheckSize = UiSx(24);     // 封面角勾选
constexpr int64_t kShelfSuppressRowClickUs = 400000; // 只挡长按行松手假 CLICKED
constexpr uint64_t kShelfCheckPaintDebounceUs = 280000;
constexpr lv_coord_t kShelfTitleGap = UiSy(6);
constexpr int kShelfCols = 3;
constexpr int kShelfRows = 3;             // 每页固定 3×3
constexpr lv_coord_t kShelfColGap = UiSx(12);
constexpr lv_coord_t kShelfRowGap = UiSy(16);    // 上下两排间距
constexpr lv_coord_t kShelfHeaderH = UiSy(40);   // 「我的书架」+ 封面/列表切换
constexpr lv_coord_t kShelfHeaderGap = UiSy(8);  // 标题行与内容区间距
constexpr lv_coord_t kShelfListRowH = UiSy(52);  // 列表行高（含底部分隔线）
constexpr lv_coord_t kShelfListIconW = UiSx(22);
constexpr lv_coord_t kShelfListColGap = UiSx(10);
constexpr lv_coord_t kShelfListTailGap = UiSx(8); // 文件名与右侧大小/> 间距
constexpr lv_coord_t kShelfViewToggleH = UiSy(34); // 切换外框高（原 30，仅放大）
constexpr lv_coord_t kShelfViewBtnW = UiSx(80);    // 单侧按钮宽，容纳中英文文案
constexpr lv_coord_t kShelfViewBtnH = UiSy(32);    // 单侧按钮高（原 28）
constexpr lv_coord_t kShelfRefreshBtnW = UiSx(68);

/** @brief 创建书架网格页 */
struct ShelfUiState;
class IPagedShelfModel;
namespace reader::book_screen { class IShelfModel; }
/** UI 线程调用。状态与模型均由调用方持有，生命周期需覆盖页面及后台扫描。 */
lv_obj_t* CreateBookshelfScreen(ShelfUiState& state, IPagedShelfModel& model);
/** UI 线程调用。通用书架实现，model 由页面状态持有到请求完成。 */
lv_obj_t* CreateBookshelfScreen(ShelfUiState& state,
                                std::shared_ptr<reader::book_screen::IShelfModel> model,
                                const char* title = nullptr,
                                lv_obj_t* (*create_login_screen)() = nullptr);
/** @brief 渲染书架当前页 */
void RenderBookshelfPage(ShelfUiState& state);
/** 兼容现有全局书架控制器的入口，实现在 book_shelf_entry.cc。 */
lv_obj_t* CreateBookshelfScreen();
lv_obj_t* CreateBookshelfScreen(IPagedShelfModel& model);
void RenderBookshelfPage();
/** @brief 返回书架封面列宽，供显示与预取共用 */
lv_coord_t ShelfBookWidth();
/** @brief 异步打开书架 */
void OpenBookshelfAsync(void* user_data);

// 列表/删除/多选：见 book_shelf_ops.h

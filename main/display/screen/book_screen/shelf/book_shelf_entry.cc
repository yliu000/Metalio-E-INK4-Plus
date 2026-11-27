#include "book_screen/shelf/book_bookshelf.h"

#include "book_screen/book_screen_priv.h"
#include "book_screen/book_nav.h"
#include "book_screen/reader/book_reader_body.h"
#include "local_shelf_model.h"

// 兼容旧的应用级导航 API。Book_State 仅在这个适配层接触；书架页面核心
// 接收显式状态和模型，后续替换控制器时不需要改页面布局实现。
lv_obj_t* CreateBookshelfScreen() {
    // SdDirectoryPage 在途任务及待机取消注册表需要稳定的模型地址。
    static LocalShelfModel local_model;
    return CreateBookshelfScreen(local_model);
}

lv_obj_t* CreateBookshelfScreen(IPagedShelfModel& model) {
    auto& state = Book_State();
    ReleaseReaderSessionForLeave();
    return CreateBookshelfScreen(state.shelf, model);
}

void RenderBookshelfPage() {
    RenderBookshelfPage(Book_State().shelf);
}

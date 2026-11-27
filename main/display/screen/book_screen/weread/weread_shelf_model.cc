#include "weread_shelf_model.h"

#include <utility>
#include <vector>

namespace reader::weread::ui {
namespace {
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
}  // namespace

ShelfLoadResult WeReadShelfModel::Load() {
    std::vector<reader::weread::RemoteBook> remote_books;
    reader::weread::Error error = reader::weread::Error::kNone;
    if (!service_.SyncShelf(remote_books, error)) {
        if (error == reader::weread::Error::kSessionExpired || error == reader::weread::Error::kLoginRequired)
            return {ShelfLoadStatus::kAuthenticationRequired, ErrorText(error)};
        return {ShelfLoadStatus::kFailed, ErrorText(error)};
    }

    books_.clear();
    books_.reserve(remote_books.size());
    for (auto& book : remote_books) {
        books_.push_back({std::move(book.book_id), std::move(book.title),
                          std::move(book.author), std::move(book.cover_url)});
    }
    return {ShelfLoadStatus::kLoaded, ""};
}

}  // namespace reader::weread::ui

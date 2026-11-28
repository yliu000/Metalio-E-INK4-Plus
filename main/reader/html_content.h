#pragma once

#include <functional>
#include <string>
#include <vector>

#include "reader_types.h"

namespace reader {

using HtmlAnchorSink = std::function<void(const std::string&, uint32_t, uint32_t)>; // 锚点名称、正文块序号及块内字节偏移

/** @brief 有界 HTML 流解析器，跨读取块保留标签、实体及段落状态。 */
class HtmlBlockParser {
public:
    /** @brief 返回不包含正文内容的解析诊断，供格式兼容问题排查使用。 */
    struct Diagnostics {
        size_t tag_count = 0;
        size_t text_chars = 0;
        size_t ignored_text_chars = 0;
        size_t image_tags = 0;
        bool saw_body = false;
        bool in_body = false;
        bool in_head = false;
        bool in_script = false;
        bool in_style = false;
        std::string tag_summary;
    };

    /** @brief 创建流式解析器，可选观察锚点对应的正文块位置。 */
    HtmlBlockParser(const std::string& base, const ContentBlockSink& sink, const HtmlAnchorSink& anchors = {},
                    bool preserve_external_images = false)
        : base_(base), anchors_(anchors), sink_(sink), preserve_external_images_(preserve_external_images) {}
    /** @brief 追加 HTML 数据块并同步输出正文，失败或消费者停止时返回 false。 */
    bool Feed(const uint8_t* data, size_t size);
    /** @brief 结束输入并输出剩余正文，返回处理是否成功。 */
    bool Finish();
    /** @brief 获取累计 HTML 结构诊断；不包含章节正文文本。 */
    Diagnostics GetDiagnostics() const {
        return {tag_count_, text_chars_, ignored_text_chars_, image_tags_, saw_body_, in_body_,
                in_head_, in_script_, in_style_, tag_summary_};
    }
private:
    bool Emit(bool more);
    bool Append(char c);
    bool Text(char c);
    bool Tag();
    void Anchor(const char* begin, const char* end);
    std::string base_; // 图片相对路径基准
    HtmlAnchorSink anchors_; // 可选锚点观察者，不改变正文分块
    uint32_t source_block_ = 0, source_offset_ = 0; // 与输出正文块一致的位置
    ContentBlockSink sink_; // 同步内容消费者
    std::string text_, tag_, entity_; // 有界段落片段、标签及实体缓冲
    bool in_tag_ = false, in_head_ = false, in_script_ = false, in_style_ = false, comment_ = false; // 解析状态
    bool in_heading_ = false; // 独立 h1 至 h6 段沿用阅读器标题样式
    bool continuation_ = false; // 当前段是否已输出过前序片段
    bool last_space_ = true; // 跨输出片段保留空白合并状态
    char quote_ = 0; // 标签属性引号
    size_t tag_count_ = 0, text_chars_ = 0, ignored_text_chars_ = 0, image_tags_ = 0;
    // 仅保存计数和标签名，不保存正文或属性；可用于诊断空正文、图片章节及隐藏区域内容。
    bool saw_body_ = false, in_body_ = false;
    std::string tag_summary_; // 最多记录前 32 个标签名
    bool preserve_external_images_ = false; // 网页章节转换时保留远端图片 URL，由调用方下载并本地化
};

/** @brief 解码常用 HTML 实体及 Unicode 数字引用。 */
std::string DecodeHtmlEntities(const std::string& in);

/** @brief 解码 EPUB 链接中的百分号编码，格式无效时返回空串。 */
std::string DecodeUrlComponent(const std::string& in);

/** @brief 解析 ZIP 内相对路径、根路径和百分号编码，拒绝外部链接及越过根目录的路径。 */
std::string NormalizeZipPath(const std::string& base_dir, const std::string& href);

}  // namespace reader

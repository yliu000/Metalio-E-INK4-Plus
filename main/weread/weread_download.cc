#include "weread_service.h"
#include "book_library.h"
#include "epub_document.h"
#include "sd_access.h"
#include "sd_paths.h"
#include <zlib.h>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_rom_md5.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <mutex>
#include <memory>
#include <mbedtls/md.h>
#include <strings.h>
#include <string_view>

// 微信读书将章节内容拆成带签名的编码分片返回。本文件负责校验和解码分片、
// 转换为本地 EPUB，并实现阅读进度上报。
namespace reader::weread {
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

// 保存远端章节标识及顺序，用于生成 EPUB，也用于将本地阅读位置映射回微信读书。
struct Chapter {
    std::string uid, title;
    uint32_t word_count = 0;
    uint32_t chapter_index = UINT32_MAX;
};
std::mutex download_mutex;

/** 将 ID 放入 URL 路径或 JSON 请求体之前进行字符校验。 */
bool SafeBookId(std::string_view id) {
    return !id.empty() && id.size() <= 63 &&
           std::all_of(id.begin(), id.end(), [](unsigned char c) {
               return std::isalnum(c) || c == '-' || c == '_';
           });
}

/** 读取 API 错误码；兼容服务端使用的两种字段拼写。 */
int ApiErrorCode(const cJSON* root) {
    auto* value = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    if (!value) value = cJSON_GetObjectItemCaseSensitive(root, "errCode");
    if (cJSON_IsNumber(value)) return value->valueint;
    if (cJSON_IsString(value) && value->valuestring) return std::atoi(value->valuestring);
    return 0;
}

/** 将整数格式化为小写十六进制，可指定补零宽度。 */
std::string Hex(unsigned n, int width = 0) {
    char out[16];
    snprintf(out, sizeof(out), "%0*x", width, n);
    return out;
}

/** MD5 辅助函数，用于生成阅读器 ID 和校验章节分片内容。 */
std::string Digest(std::string_view value) {
    md5_context_t context;
    uint8_t digest[16];
    esp_rom_md5_init(&context);
    esp_rom_md5_update(&context, value.data(), value.size());
    esp_rom_md5_final(digest, &context);
    std::string out;
    for (auto byte : digest)
        out += Hex(byte, 2);
    return out;
}

// 将书籍或章节 ID 转换为 Web 阅读接口要求的不透明 ID。数字 ID 按每组九位编码；
// 其他 ID 按字节编码。摘要片段用于标识格式并提供校验信息。
std::string ReaderId(const std::string &id) {
    const auto hash = Digest(id);
    const bool numeric = id.find_first_not_of("0123456789") == std::string::npos;
    std::string out = hash.substr(0, 3) + (numeric ? "32" : "42") + hash.substr(30);
    if (numeric) {
        for (size_t i = 0; i < id.size(); i += 9) {
            if (i) out += 'g';
            auto chunk = Hex(strtoul(id.substr(i, 9).c_str(), nullptr, 10));
            out += Hex(chunk.size(), 2) + chunk;
        }
    } else {
        std::string bytes;
        for (unsigned char c : id)
            bytes += Hex(c);
        out += Hex(bytes.size(), 2) + bytes;
    }
    if (out.size() < 20) out += hash.substr(0, 20 - out.size());
    return out + Digest(out).substr(0, 3);
}

/** 构造获取单个章节内容分片所需的签名请求体。 */
std::string ContentRequest(const std::string &book, const std::string &chapter, const std::string &token) {
    auto now = time(nullptr);
    if (now < 1600000000) return {};
    if (ReaderId(std::to_string(now)) == token) ++now;
    const auto pc = ReaderId(std::to_string(now));
    unsigned r = esp_random() % 10000;
    const auto random = std::to_string(r * r);
    auto query = "b=" + book + "&c=" + chapter + "&ct=" + std::to_string(now) + "&pc=" + pc +
                 "&prevChapter=false&ps=" + token + "&r=" + random + "&sc=1&st=0";
    uint32_t a = 0x15051505, b = a;
    for (size_t i = query.size(); i > 1; i -= 2) {
        a ^= uint32_t(query[i - 1]) << ((query.size() - i + 1) % 30);
        b ^= uint32_t(query[i - 2]) << ((i - 1) % 30);
    }
    return "{\"b\":\"" + book + "\",\"c\":\"" + chapter + "\",\"ct\":" + std::to_string(now) + ",\"pc\":\"" +
           pc + "\",\"ps\":\"" + token + "\",\"r\":" + random +
           ",\"sc\":1,\"st\":0,\"prevChapter\":\"false\",\"s\":\"" + Hex((a & 0x7fffffff) + (b & 0x7fffffff)) +
           "\"}";
}

/**
 * 还原微信读书章节分片的字节排列，并解码 URL 安全的 Base64 内容。
 * 调用方会先校验各分片开头的 MD5，再合并分片内容。
 */
bool Decode(std::string &data) {
    if (data.size() < 5) return false;
    data.erase(0, 1);
    std::vector<size_t> swaps;
    const size_t length = data.size();
    if (length < 11)
        swaps = {0, 2};
    else {
        const size_t tail = std::min<size_t>(4, (length + 9) / 10);
        std::string digits;
        for (size_t i = 0; i < tail; ++i) {
            unsigned value = static_cast<unsigned char>(data[length - 1 - i]), spread = 0;
            for (unsigned bit = 0; bit < 8; ++bit)
                spread |= ((value >> bit) & 1) << (2 * bit);
            digits += std::to_string(spread);
        }
        const size_t modulus = length - tail - 2, step = std::to_string(modulus).size();
        for (size_t i = 0; swaps.size() < 10 && i + step < digits.size(); i += step) {
            for (size_t j : {i, i + 1})
                swaps.push_back(strtoul(digits.substr(j, step).c_str(), nullptr, 10) % modulus);
        }
    }
    if (swaps.empty()) return false;
    for (size_t i = swaps.size(); i >= 2; i -= 2)
        for (size_t delta : {1, 0})
            std::swap(data[swaps[i - 1] + delta], data[swaps[i - 2] + delta]);
    uint32_t accumulator = 0;
    unsigned bits = 0;
    size_t written = 0;
    for (unsigned char c : data) {
        unsigned n;
        if (c >= 'A' && c <= 'Z')
            n = c - 'A';
        else if (c >= 'a' && c <= 'z')
            n = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            n = c - '0' + 52;
        else if (c == '-' || c == '+')
            n = 62;
        else if (c == '_' || c == '/')
            n = 63;
        else if (c == '=' || isspace(c))
            continue;
        else
            return false;
        accumulator = (accumulator << 6) | n;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            data[written++] = accumulator >> bits;
        }
    }
    data.resize(written);
    return written && bits != 6;
}

/** 转义文本，供下载章节时生成 XHTML 片段使用。 */
std::string Xml(std::string_view value) {
    std::string result;
    for (unsigned char c : value) {
        if (c == '&')
            result += "&amp;";
        else if (c == '<')
            result += "&lt;";
        else if (c == '>')
            result += "&gt;";
        else if (c >= 32 || c == '\n' || c == '\t' || c == '\r')
            result += c;
    }
    return result;
}

/** 按 JavaScript 的 encodeURIComponent 规则对单个值进行百分号编码。 */
std::string UrlEncode(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' ||
            c == '(' || c == ')') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

/** 对 JSON 字符串进行转义，保留 UTF-8 字节序列。 */
std::string JsonEscape(std::string_view value) {
    std::string out;
    for (unsigned char c : value) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            static constexpr char hex[] = "0123456789abcdef";
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 0x0f];
        } else out += static_cast<char>(c);
    }
    return out;
}

/** 根据本客户端的 User-Agent 生成 Web 阅读器使用的 appId。 */
std::string WebAppId() {
    constexpr std::string_view ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/135.0 Safari/537.36";
    std::string prefix;
    size_t start = 0;
    for (int i = 0; i < 12 && start < ua.size(); ++i) {
        const auto end = ua.find(' ', start);
        const auto length = (end == ua.npos ? ua.size() : end) - start;
        prefix += char('0' + length % 10);
        if (end == ua.npos) break;
        start = end + 1;
    }
    uint32_t hash = 0;
    for (unsigned char c : ua) hash = (131 * hash + c) & 0x7fffffff;
    return "wb" + prefix + "h" + std::to_string(hash);
}

/**
 * 递归读取 chapterInfos 不同响应结构中的章节记录。
 * UID 无效时整体解析失败，避免本地 EPUB 章节顺序与远端映射悄然错位。
 */
bool ReadToc(const cJSON *node, std::vector<Chapter> &chapters) {
    if (!node) return false;
    if (cJSON_IsArray(node)) {
        for (auto *item = node->child; item; item = item->next)
            if (!ReadToc(item, chapters)) return false;
    } else if (auto *id = cJSON_GetObjectItemCaseSensitive(node, "chapterUid")) {
        std::string uid;
        if (cJSON_IsString(id))
            uid = id->valuestring;
        else if (cJSON_IsNumber(id) && id->valueint >= 0)
            uid = std::to_string(id->valueint);
        if (uid.empty() || uid.size() > 32 || uid.find_first_not_of("0123456789") != std::string::npos)
            return false;
        auto title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(node, "title"));
        auto *words = cJSON_GetObjectItemCaseSensitive(node, "wordCount");
        auto *chapter_index = cJSON_GetObjectItemCaseSensitive(node, "chapterIdx");
        chapters.push_back({uid, title ? title : uid,
                            cJSON_IsNumber(words) && words->valuedouble > 0
                                ? static_cast<uint32_t>(words->valuedouble) : 0,
                            cJSON_IsNumber(chapter_index) && chapter_index->valuedouble >= 0
                                ? static_cast<uint32_t>(chapter_index->valuedouble) : UINT32_MAX});
    } else {
        for (auto key : {"data", "updated", "chapterInfos"}) {
            if (auto *child = cJSON_GetObjectItemCaseSensitive(node, key)) return ReadToc(child, chapters);
        }
    }
    return true;
}

/**
 * 用于写入未压缩 EPUB 条目的简易 ZIP 写入器。
 *
 * 阅读器需要 ZIP 格式的 EPUB。这里将条目直接存储而不压缩，避开此前导致
 * book_open 任务栈溢出的 minizip 写入路径。调用方先写入临时文件并校验，
 * 再原子替换正式缓存文件。
 */
struct Archive {
    struct Entry { std::string name; uint32_t crc; uint32_t size; uint32_t offset; };
    FILE* file = nullptr;
    std::vector<Entry> entries;
    ~Archive() {
        if (file) fclose(file);
    }
    /** 以小端序写入 ZIP 整数；ZIP 二进制字段均采用小端序。 */
    static bool Put16(FILE* out, uint16_t value) {
        const unsigned char bytes[] = {static_cast<unsigned char>(value), static_cast<unsigned char>(value >> 8)};
        return fwrite(bytes, 1, sizeof(bytes), out) == sizeof(bytes);
    }
    static bool Put32(FILE* out, uint32_t value) {
        const unsigned char bytes[] = {static_cast<unsigned char>(value), static_cast<unsigned char>(value >> 8),
                                       static_cast<unsigned char>(value >> 16), static_cast<unsigned char>(value >> 24)};
        return fwrite(bytes, 1, sizeof(bytes), out) == sizeof(bytes);
    }
    bool Begin(const char* path) { file = fopen(path, "wb"); return file != nullptr; }
    /** 写入一个 ZIP 本地文件头及对应的未压缩条目内容。 */
    bool Add(const std::string &name, const std::string &bytes) {
        if (!file || name.size() > UINT16_MAX || bytes.size() > UINT32_MAX || entries.size() >= UINT16_MAX) return false;
        const long position = ftell(file);
        if (position < 0 || static_cast<unsigned long>(position) > UINT32_MAX) return false;
        const auto crc = crc32(0, reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size()));
        if (!Put32(file, 0x04034b50) || !Put16(file, 20) || !Put16(file, 0) || !Put16(file, 0) ||
            !Put16(file, 0) || !Put16(file, 0) || !Put32(file, crc) || !Put32(file, bytes.size()) ||
            !Put32(file, bytes.size()) || !Put16(file, name.size()) || !Put16(file, 0) ||
            fwrite(name.data(), 1, name.size(), file) != name.size() ||
            fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) return false;
        entries.push_back({name, static_cast<uint32_t>(crc), static_cast<uint32_t>(bytes.size()),
                           static_cast<uint32_t>(position)});
        return true;
    }
    /** 写入中央目录和结束记录，然后刷新并关闭文件。 */
    bool Close() {
        if (!file) return false;
        const long central_start = ftell(file);
        if (central_start < 0 || static_cast<unsigned long>(central_start) > UINT32_MAX) return false;
        for (const auto& entry : entries) {
            if (!Put32(file, 0x02014b50) || !Put16(file, 20) || !Put16(file, 20) || !Put16(file, 0) ||
                !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) || !Put32(file, entry.crc) ||
                !Put32(file, entry.size) || !Put32(file, entry.size) || !Put16(file, entry.name.size()) ||
                !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) ||
                !Put32(file, 0) || !Put32(file, entry.offset) ||
                fwrite(entry.name.data(), 1, entry.name.size(), file) != entry.name.size()) return false;
        }
        const long end = ftell(file);
        if (end < central_start || static_cast<unsigned long>(end) > UINT32_MAX) return false;
        const auto central_size = static_cast<uint32_t>(end - central_start);
        const bool ok = Put32(file, 0x06054b50) && Put16(file, 0) && Put16(file, 0) &&
                        Put16(file, entries.size()) && Put16(file, entries.size()) && Put32(file, central_size) &&
                        Put32(file, central_start) && Put16(file, 0) && fflush(file) == 0;
        const bool closed = fclose(file) == 0;
        file = nullptr;
        return ok && closed;
    }
};
struct TempFile {
    std::string path;
    /** 无论下载在哪条提前返回路径结束，都删除未完成的临时文件。 */
    ~TempFile() { remove(path.c_str()); }
};
} // namespace

/**
 * 获取进度上报所需的当前目录和 Web 阅读器令牌。
 * 此函数会阻塞执行网络请求，必须由阅读器准备 worker 调用。
 */
bool WeReadService::LoadProgressContext(const std::string& book_id, ProgressContext& out, Error& error) {
    out = {};
    error = Error::kNone;
    if (!SafeBookId(book_id)) { error = last_error_ = Error::kInvalidBook; return false; }
    std::string response;
    int status = 0;
    if (!Request("POST", "/web/book/chapterInfos", "{\"bookIds\":[\"" + book_id + "\"]}",
                 response, status) || status != 200) {
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "progress context TOC request failed book=%s status=%d error=%d",
                 book_id.c_str(), status, static_cast<int>(error));
        return false;
    }
    Json toc(cJSON_ParseWithLength(response.c_str(), response.size()), cJSON_Delete);
    std::vector<Chapter> chapters;
    if (!toc || !ReadToc(toc.get(), chapters) || chapters.empty()) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW("WeRead", "progress context: invalid chapter list bytes=%u", static_cast<unsigned>(response.size()));
        return false;
    }
    out.chapter_uids.reserve(chapters.size());
    for (const auto& chapter : chapters) {
        out.chapter_uids.push_back(chapter.uid);
        out.chapter_word_counts.push_back(chapter.word_count);
        out.chapter_indices.push_back(chapter.chapter_index == UINT32_MAX
                                          ? static_cast<uint32_t>(out.chapter_indices.size())
                                          : chapter.chapter_index);
    }
    const auto path = "/web/reader/" + ReaderId(book_id) + "k" + ReaderId(chapters.front().uid);
    const auto referer = "https://weread.qq.com" + path;
    if (!Request("GET", path, {}, response, status, false, referer.c_str()) || status != 200) {
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "progress context reader request failed book=%s status=%d error=%d",
                 book_id.c_str(), status, static_cast<int>(error));
        out = {};
        return false;
    }
    // Reader HTML 将初始状态嵌在 JavaScript 中，并非直接返回 JSON。
    // 这里只提取带引号的标量令牌；不要记录令牌值，它们可用于请求书籍内容和上报进度。
    auto extract = [&](const char* key, std::string& value, bool string_required) {
        const std::string needle = std::string("\"") + key + "\"";
        auto pos = response.find(needle);
        if (pos == std::string::npos) return false;
        pos = response.find(':', pos + needle.size());
        if (pos == std::string::npos) return false;
        ++pos;
        while (pos < response.size() && std::isspace(static_cast<unsigned char>(response[pos]))) ++pos;
        if (pos == response.size()) return false;
        if (response[pos] == '"') {
            const size_t start = ++pos;
            bool escaped = false;
            for (; pos < response.size(); ++pos) {
                if (escaped) { escaped = false; continue; }
                if (response[pos] == '\\') { escaped = true; continue; }
                if (response[pos] == '"') break;
            }
            if (pos == response.size() || pos - start > 256) return false;
            value = response.substr(start, pos - start);
            return !value.empty();
        }
        if (string_required) return false;
        const size_t start = pos;
        while (pos < response.size() && response[pos] != ',' && response[pos] != '}' &&
               response[pos] != ']' && !std::isspace(static_cast<unsigned char>(response[pos]))) ++pos;
        if (pos == start || pos - start > 32) return false;
        value = response.substr(start, pos - start);
        return value != "null";
    };
    if (!extract("psvts", out.psvts, true) || !extract("token", out.token, true)) {
        ESP_LOGW("WeRead", "progress context: reader token missing bytes=%u", static_cast<unsigned>(response.size()));
        error = last_error_ = Error::kProtocol;
        out = {};
        return false;
    }
    const bool has_pclts = extract("pclts", out.pclts, false);
    ESP_LOGI("WeRead", "progress context ready chapters=%u psvts_len=%u token_present=1 pclts_present=%d",
             static_cast<unsigned>(out.chapter_uids.size()), static_cast<unsigned>(out.psvts.size()),
             has_pclts ? 1 : 0);
    return true;
}

/**
 * 将阅读位置快照上传到微信读书 Web 阅读接口。chapter_index 用于选择已保存目录中的
 * 远端章节；chapter_offset 是当前可获得的本地估算偏移；reading_seconds 是上次成功
 * 上报后的有效阅读秒数。此函数同步签名并发送 HTTP 请求，只能在 worker 中调用。
 */
bool WeReadService::ReportProgress(const std::string& book_id, const ProgressContext& context,
                                  int chapter_index, uint32_t chapter_offset, int progress_percent,
                                  uint32_t reading_seconds, const std::string& summary, Error& error) {
    error = Error::kNone;
    if (!SafeBookId(book_id) || context.chapter_uids.empty() || context.psvts.empty() || context.token.empty()) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW("WeRead", "read report rejected: progress context incomplete");
        return false;
    }
    const auto idx = std::clamp(chapter_index, 0, static_cast<int>(context.chapter_uids.size()) - 1);
    const auto source_chapter_index = static_cast<size_t>(idx) < context.chapter_indices.size()
                                          ? context.chapter_indices[idx] : static_cast<uint32_t>(idx);
    const auto now = static_cast<uint64_t>(time(nullptr));
    const auto ts = now * 1000;
    const auto rn = esp_random() % 1000;
    // 微信读书使用时间戳、随机数和阅读器令牌计算 sg；再按字段名排序、URL 编码，
    // 计算 s 签名。
    char digest[65]{};
    const auto sg_input = std::to_string(ts) + std::to_string(rn) + context.token;
    uint8_t hash[32];
    const auto* sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!sha256 || mbedtls_md(sha256, reinterpret_cast<const unsigned char*>(sg_input.data()),
                              sg_input.size(), hash) != 0) {
        error = last_error_ = Error::kUnavailable;
        return false;
    }
    for (size_t i = 0; i < sizeof(hash); ++i) std::snprintf(digest + i * 2, 3, "%02x", hash[i]);
    const auto bid = ReaderId(book_id), cid = ReaderId(context.chapter_uids[idx]);
    const auto app_id = WebAppId();
    const auto pc = context.pclts.empty() || context.pclts == "0" ? ReaderId(std::to_string(now)) : context.pclts;
    const int pr = std::clamp(progress_percent, 0, 100);
    const auto seconds = std::min<uint32_t>(reading_seconds, 86400);
    ESP_LOGI("WeRead", "progress upload request book=%s chapter=%u chapter_uid=%s progress=%d offset=%u rt=%u",
             book_id.c_str(), static_cast<unsigned>(source_chapter_index),
             context.chapter_uids[idx].c_str(), pr, static_cast<unsigned>(chapter_offset),
             static_cast<unsigned>(seconds));
    const auto query = "appId=" + UrlEncode(app_id) + "&b=" + UrlEncode(bid) + "&c=" + UrlEncode(cid) +
        "&ci=" + std::to_string(source_chapter_index) + "&co=" + std::to_string(chapter_offset) +
        "&ct=" + std::to_string(now) + "&pc=" + UrlEncode(pc) + "&pr=" + std::to_string(pr) +
        "&ps=" + UrlEncode(context.psvts) + "&rn=" + std::to_string(rn) +
        "&rt=" + std::to_string(seconds) + "&sg=" + digest + "&sm=" + UrlEncode(summary) +
        "&ts=" + std::to_string(ts);
    uint32_t a = 0x15051505, b = a;
    for (size_t i = query.size(); i > 1; i -= 2) {
        a ^= uint32_t(static_cast<unsigned char>(query[i - 1])) << ((query.size() - i + 1) % 30);
        b ^= uint32_t(static_cast<unsigned char>(query[i - 2])) << ((i - 1) % 30);
    }
    char signature[16];
    std::snprintf(signature, sizeof(signature), "%x", (a & 0x7fffffff) + (b & 0x7fffffff));
    // JSON 字段必须与上面的规范签名字符串一致。修改签名字段时，两处都要同步调整。
    std::string body = "{\"appId\":\"" + app_id + "\",\"b\":\"" + bid + "\",\"c\":\"" + cid +
        "\",\"ci\":" + std::to_string(source_chapter_index) + ",\"co\":" + std::to_string(chapter_offset) +
        ",\"ct\":" + std::to_string(now) + ",\"pc\":\"" + JsonEscape(pc) + "\",\"pr\":" +
        std::to_string(pr) + ",\"ps\":\"" + JsonEscape(context.psvts) + "\",\"rn\":" + std::to_string(rn) +
        ",\"rt\":" + std::to_string(seconds) + ",\"sg\":\"" + digest + "\",\"sm\":\"" +
        JsonEscape(summary) + "\",\"ts\":" +
        std::to_string(ts) + ",\"s\":\"" + signature + "\"}";
    std::string response;
    int status = 0;
    if (!Request("POST", "/web/book/read", body, response, status)) {
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "read report request failed status=%d error=%d", status, static_cast<int>(error));
        return false;
    }
    Json root(cJSON_ParseWithLength(response.c_str(), response.size()), cJSON_Delete);
    // 读进度请求和拉书架/进度一样，可能在 HTTP 200 下返回会话过期码。
    // 用 refresh token 续期后重发一次，避免把可恢复的登录过期当作普通协议错误。
    if (status == 401 || (root && ApiErrorCode(root.get()) == -2012)) {
        ESP_LOGW("WeRead", "read report session expired; attempting renewal book=%s", book_id.c_str());
        root.reset();
        if (!RenewSession()) {
            error = last_error_ = Error::kSessionExpired;
            ESP_LOGW("WeRead", "read report renewal failed book=%s", book_id.c_str());
            return false;
        }
        response.clear();
        status = 0;
        if (!Request("POST", "/web/book/read", body, response, status)) {
            error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
            ESP_LOGW("WeRead", "read report retry request failed status=%d error=%d",
                     status, static_cast<int>(error));
            return false;
        }
        root.reset(cJSON_ParseWithLength(response.c_str(), response.size()));
    }
    if (status != 200 || !root || !cJSON_IsObject(root.get()) || ApiErrorCode(root.get()) != 0) {
        const int api_error = root ? ApiErrorCode(root.get()) : 0;
        error = last_error_ = (status == 401 || api_error == -2012)
                                 ? Error::kSessionExpired : Error::kProtocol;
        ESP_LOGW("WeRead", "read report rejected: unexpected response book=%s bytes=%u api_error=%d",
                 book_id.c_str(), static_cast<unsigned>(response.size()), api_error);
        return false;
    }
    ESP_LOGI("WeRead", "read report HTTP response parsed book=%s chapter=%u uid=%s progress=%d bytes=%u; remote read-back is separate",
             book_id.c_str(), static_cast<unsigned>(source_chapter_index),
             context.chapter_uids[idx].c_str(), pr, static_cast<unsigned>(response.size()));
    return true;
}

/**
 * 下载微信读书书籍，并将其作为本地 EPUB 原子安装。
 *
 * 获取目录、下载并校验各章节分片。如果服务端没有直接返回完整 EPUB，就将章节文本或
 * HTML 转为 XHTML；随后校验临时归档并替换缓存目标文件。网络和存储操作均为同步阻塞，
 * 必须在 worker 中执行。progress 是可选的粗略进度回调，供阅读器准备页面显示。
 */
Error WeReadService::DownloadBook(const RemoteBook &book, void (*progress)(int, void*), void* progress_user) try {
    std::unique_lock<std::mutex> lock(download_mutex, std::try_to_lock);
    if (!lock) {
        ESP_LOGW("WeRead", "download rejected: another download is active");
        return Error::kUnavailable;
    }
    sd_access::Transaction access;
    if (!access || !store_.EnsureStore()) return Error::kStorage;
    auto destination = store_.LocalEpubPath(book);
    if (destination.empty()) return Error::kInvalidBook;
    TempFile temp{std::string(SD_PATH_WEREAD_BOOKS) + "/.download-" + book.book_id + ".part"};
    remove(temp.path.c_str());
    int status = 0;
    std::string response;
    // 统一处理多次下载请求中的 HTTP/API 错误。传入 raw 时，将完整 EPUB 响应直接写入
    // 临时文件；其他请求的响应保留在 response 中供后续解析。
    auto fetch = [&](const char *method, const std::string &path, const std::string &body,
                     const char *referer = nullptr, const char *raw = nullptr) {
        if (!Request(method, path, body, response, status, false, referer, raw)) return last_error_;
        if (status == 401) return Error::kSessionExpired;
        if (status == 403) {
            ESP_LOGW("WeRead", "download request forbidden path=%s", path.c_str());
            return Error::kUnavailable;
        }
        if (status != 200) {
            ESP_LOGW("WeRead", "download request failed path=%s status=%d", path.c_str(), status);
            return Error::kNetwork;
        }
        if (response.size() < 4096 && response.starts_with("{")) {
            Json json(cJSON_Parse(response.c_str()), cJSON_Delete);
            for (auto key : {"errCode", "errcode"}) {
                auto *code = cJSON_GetObjectItemCaseSensitive(json.get(), key);
                if (cJSON_IsNumber(code) && code->valueint) {
                    ESP_LOGW("WeRead", "download API error path=%s field=%s code=%d", path.c_str(), key,
                             code->valueint);
                    return code->valueint == -2012 ? Error::kSessionExpired : Error::kUnavailable;
                }
            }
        }
        return Error::kNone;
    };
    ESP_LOGI("WeRead", "download started");
    // chapterInfos 同时决定生成的 EPUB spine 顺序，以及每个本地章节对应的远端 chapterUid。
    auto error = fetch("POST", "/web/book/chapterInfos", "{\"bookIds\":[\"" + book.book_id + "\"]}");
    if (error != Error::kNone) {
        ESP_LOGW("WeRead", "chapter list request failed error=%d", static_cast<int>(error));
        return error;
    }
    std::vector<Chapter> chapters;
    {
        Json toc(cJSON_Parse(response.c_str()), cJSON_Delete);
        if (!ReadToc(toc.get(), chapters) || chapters.empty()) return Error::kProtocol;
    }

    ESP_LOGI("WeRead", "download TOC chapters=%u", static_cast<unsigned>(chapters.size()));
    if (progress) progress(5, progress_user);
    const auto bid = ReaderId(book.book_id);
    std::string token, manifest, spine, nav;
    Archive archive;
    bool whole = false;
    for (size_t i = 0; i < chapters.size(); ++i) {
        if (sd_access::IsQuiescing()) return Error::kCancelled;
        const auto cid = ReaderId(chapters[i].uid);
        const auto path = "/web/reader/" + bid + "k" + cid;
        const auto referer = "https://weread.qq.com" + path;
        if (token.empty()) {
            error = fetch("GET", path, {}, referer.c_str());
            if (error != Error::kNone) return error;
            auto key = response.find("\"psvts\"");
            if (key == response.npos) {
                ESP_LOGW("WeRead", "reader page missing psvts token bytes=%u content_type=response",
                         static_cast<unsigned>(response.size()));
                return Error::kUnavailable;
            }
            auto colon = response.find(':', key + 7);
            auto start = response.find('"', colon);
            if (start == response.npos) return Error::kProtocol;
            auto end = response.find('"', start + 1);
            if (end == response.npos || end - start > 128) return Error::kProtocol;
            token = response.substr(start + 1, end - start - 1);
            if (token.empty() ||
                token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~") !=
                    token.npos)
                return Error::kProtocol;
        }
        auto shard = [&](const char *suffix, const char *raw = nullptr) {
            auto body = ContentRequest(bid, cid, token);
            if (body.empty()) return Error::kProtocol;
            return fetch("POST", std::string("/web/book/chapter/") + suffix, body, referer.c_str(), raw);
        };
        // 第一个响应为空时，可能表示微信读书已将完整 EPUB 直接写入 raw 指定的路径；
        // 否则响应内容是编码后的章节分片。
        error = shard("e_0", i == 0 ? temp.path.c_str() : nullptr);
        if (error != Error::kNone) return error;
        if (i == 0 && response.empty()) {
            whole = true;
            break;
        }
        bool plain = false;
        if (response.starts_with("{")) {
            Json json(cJSON_Parse(response.c_str()), cJSON_Delete);
            if (!cJSON_GetObjectItemCaseSensitive(json.get(), "bookId")) {
                ESP_LOGW("WeRead", "chapter shard returned unexpected JSON bytes=%u",
                         static_cast<unsigned>(response.size()));
                return Error::kUnavailable;
            }
            plain = true;
        }
        std::string content;
        // 每个分片开头都带有其内容的 MD5。先校验再合并，避免截断的响应进入解码器。
        for (auto part :
             plain ? std::vector<const char *>{"t_0", "t_1"} : std::vector<const char *>{"e_0", "e_1", "e_3"}) {
            if (strcmp(part, "e_0") != 0) {
                vTaskDelay(pdMS_TO_TICKS(150));
                error = shard(part);
                if (error != Error::kNone) return error;
            }
            if (response.size() <= 32 ||
                strncasecmp(response.c_str(), Digest(std::string_view(response).substr(32)).c_str(), 32) != 0)
                return Error::kProtocol;
            content.append(response, 32);
        }
        if (!Decode(content)) return Error::kProtocol;
        // 某些书籍解码第一个响应后，得到的就是完整 EPUB。
        if (i == 0 && content.starts_with("PK\003\004")) {
            FILE *f = fopen(temp.path.c_str(), "wb");
            if (!f) return Error::kStorage;
            bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
            if (fclose(f) != 0 || !ok) return Error::kStorage;
            whole = true;
            break;
        }
        if (!archive.file) {
            if (!archive.Begin(temp.path.c_str()) || !archive.Add("mimetype", "application/epub+zip") ||
                !archive.Add(
                    "META-INF/container.xml",
                    R"(<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)"))
                return Error::kStorage;
        }
        auto id = "c" + std::to_string(i + 1);
        auto title = Xml(chapters[i].title);
        std::string xhtml =
            "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>" + title + "</title></head><body>";
        if (plain) {
            // 纯文本章节按原文换行拆分为 XHTML 段落。
            size_t start = 0;
            while (start < content.size()) {
                const auto end = content.find('\n', start);
                xhtml += "<p>" + Xml(std::string_view(content).substr(start, end - start)) + "</p>";
                if (end == content.npos) break;
                start = end + 1;
            }
        } else {
            // 使用阅读器的 HTML 块解析器保留文本并剔除标记，再转义后写入 XHTML。
            if (content.find('<') == content.npos) {
                ESP_LOGW("WeRead", "decoded chapter has no HTML markup chapter=%u bytes=%u",
                         static_cast<unsigned>(i + 1), static_cast<unsigned>(content.size()));
                return Error::kUnavailable;
            }
            bool has_text = false;
            HtmlBlockParser parser("", [&](ContentBlock &&block) {
                if (block.kind == ContentKind::kText && !block.text.empty()) {
                    has_text = true;
                    if (!block.continuation) xhtml += "<p>";
                    xhtml += Xml(block.text);
                    if (!block.continues) xhtml += "</p>";
                }
                return true;
            });
            if (!parser.Feed(reinterpret_cast<const uint8_t *>(content.data()), content.size()) ||
                !parser.Finish() || !has_text)
            {
                ESP_LOGW("WeRead", "chapter HTML parse failed chapter=%u bytes=%u text=%d",
                         static_cast<unsigned>(i + 1), static_cast<unsigned>(content.size()), has_text ? 1 : 0);
                return Error::kUnavailable;
            }
        }
        xhtml += "</body></html>";
        if (!archive.Add(id + ".xhtml", xhtml)) return Error::kStorage;
        manifest += "<item id=\"" + id + "\" href=\"" + id + ".xhtml\" media-type=\"application/xhtml+xml\"/>";
        spine += "<itemref idref=\"" + id + "\"/>";
        nav += "<li><a href=\"" + id + ".xhtml\">" + title + "</a></li>";
        ESP_LOGI("WeRead", "download chapter %u/%u", (unsigned)i + 1, (unsigned)chapters.size());
        if (progress) progress(5 + static_cast<int>((i + 1) * 65 / chapters.size()), progress_user);
    }
    if (!whole) {
        // 所有章节文档写完后，再补齐 EPUB 包元数据。
        auto opf = "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" "
                   "unique-identifier=\"uid\"><metadata "
                   "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:identifier id=\"uid\">" +
                   book.book_id + "</dc:identifier><dc:title>" + Xml(book.title) + "</dc:title><dc:creator>" +
                   Xml(book.author) + "</dc:creator><dc:language>zh</dc:language></metadata><manifest>" +
                   manifest +
                   "<item id=\"nav\" properties=\"nav\" href=\"nav.xhtml\" "
                   "media-type=\"application/xhtml+xml\"/></manifest><spine>" +
                   spine + "</spine></package>";
        if (!archive.Add("book.opf", opf) ||
            !archive.Add("nav.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\" "
                                      "xmlns:epub=\"http://www.idpf.org/2007/ops\"><head><title>目录</title></"
                                      "head><body><nav epub:type=\"toc\"><ol>" +
                                          nav + "</ol></nav></body></html>") ||
            !archive.Close())
            return Error::kStorage;
    }
    // 替换已有缓存前先校验完整归档，避免损坏的新文件覆盖可用副本。
    EpubDocument epub;
    if (!epub.Open(temp.path.c_str(), false) || epub.SpineCount() == 0) return Error::kProtocol;
    epub.Close();
    if (!store_.AtomicReplace(temp.path, destination)) return Error::kStorage;
    InvalidateBookLibraryCache();
    ESP_LOGI("WeRead", "download committed to local shelf");
    return Error::kNone;
} catch (const std::bad_alloc &) {
    ESP_LOGW("WeRead", "not enough memory to download chapter");
    return Error::kUnavailable;
}
} // namespace reader::weread

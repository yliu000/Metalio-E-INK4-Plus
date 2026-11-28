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
#include <strings.h>
#include <string_view>

namespace reader::weread {
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
struct Chapter {
    std::string uid, title;
};
std::mutex download_mutex;

std::string Hex(unsigned n, int width = 0) {
    char out[16];
    snprintf(out, sizeof(out), "%0*x", width, n);
    return out;
}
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

// Web reader identifiers encode numeric values in groups of nine decimal digits.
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
        chapters.push_back({uid, title ? title : uid});
    } else {
        for (auto key : {"data", "updated", "chapterInfos"}) {
            if (auto *child = cJSON_GetObjectItemCaseSensitive(node, key)) return ReadToc(child, chapters);
        }
    }
    return true;
}

struct Archive {
    struct Entry { std::string name; uint32_t crc; uint32_t size; uint32_t offset; };
    FILE* file = nullptr;
    std::vector<Entry> entries;
    ~Archive() {
        if (file) fclose(file);
    }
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
    ~TempFile() { remove(path.c_str()); }
};
} // namespace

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
            size_t start = 0;
            while (start < content.size()) {
                const auto end = content.find('\n', start);
                xhtml += "<p>" + Xml(std::string_view(content).substr(start, end - start)) + "</p>";
                if (end == content.npos) break;
                start = end + 1;
            }
        } else {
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

#include "news_client.h"

#include <esp_http_client.h>
#include <esp_log.h>
#include <cJSON.h>
#include <algorithm>
#include <sstream>

namespace finance {

static const char* TAG = "FinanceNewsClient";
static constexpr const char* kBaseUrl = "https://ai-news-search.futunn.com/news_search";

FinanceNewsClient::~FinanceNewsClient() {}

void FinanceNewsClient::FetchWatchlistNews(const std::vector<std::string>& symbols,
                                           std::function<void(const std::vector<NewsItem>&, const std::string&)> cb) {
    if (symbols.empty()) {
        cb({}, "empty symbols");
        return;
    }

    std::vector<NewsItem> all_items;
    std::string first_error;

    for (const auto& symbol : symbols) {
        std::vector<NewsItem> items;
        std::string err;
        if (FetchSingle(symbol, &items, &err)) {
            for (auto& item : items) {
                item.symbol = symbol;
                all_items.push_back(std::move(item));
            }
        } else if (first_error.empty()) {
            first_error = err;
        }
        // 简单限流：每只间隔 100ms
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    MergeAndDedup(&all_items);

    // 截取前 max_cache_ 条
    if (all_items.size() > max_cache_) {
        all_items.resize(max_cache_);
    }

    cache_ = all_items;
    cb(all_items, first_error);
}

bool FinanceNewsClient::FetchWatchlistNewsSync(const std::vector<std::string>& symbols,
                                               std::vector<NewsItem>* out_items,
                                               std::string* out_error) {
    std::vector<NewsItem> all_items;
    std::string first_error;

    for (const auto& symbol : symbols) {
        std::vector<NewsItem> items;
        std::string err;
        if (FetchSingle(symbol, &items, &err)) {
            for (auto& item : items) {
                item.symbol = symbol;
                all_items.push_back(std::move(item));
            }
        } else if (first_error.empty()) {
            first_error = err;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    MergeAndDedup(&all_items);
    if (all_items.size() > max_cache_) {
        all_items.resize(max_cache_);
    }

    *out_items = std::move(all_items);
    *out_error = std::move(first_error);
    return out_error->empty();
}

bool FinanceNewsClient::FetchSingle(const std::string& symbol,
                                    std::vector<NewsItem>* out_items,
                                    std::string* out_error) {
    // Use heap-allocated string to reduce stack usage
    std::string url = kBaseUrl;
    url += "?keyword=" + UrlEncode(symbol);
    url += "&size=" + std::to_string(size_);
    url += "&news_type=" + std::to_string(news_type_);
    url += "&lang=zh-CN";
    url += "&sort_type=2";

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = 10000;
    config.buffer_size = 4096;
    config.user_agent = "XiaoZhi-Finance/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        *out_error = "Failed to init HTTP client";
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        *out_error = "HTTP open failed: " + std::string(esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        *out_error = "HTTP status: " + std::to_string(status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    std::string response;
    if (content_length > 0) {
        response.reserve(std::min<int64_t>(content_length, 32768));
    }
    char buf[512];
    int read;
    while ((read = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
        response.append(buf, read);
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (response.empty()) {
        *out_error = "Empty response";
        return false;
    }

    cJSON* root = cJSON_Parse(response.c_str());
    if (!root) {
        *out_error = "JSON parse failed";
        return false;
    }

    cJSON* code = cJSON_GetObjectItem(root, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        cJSON* msg = cJSON_GetObjectItem(root, "message");
        *out_error = cJSON_IsString(msg) ? msg->valuestring : "API error";
        cJSON_Delete(root);
        return false;
    }

    cJSON* data = cJSON_GetObjectItem(root, "data");
    if (!cJSON_IsArray(data)) {
        cJSON_Delete(root);
        return true;  // 无数据不算错
    }

    int count = cJSON_GetArraySize(data);
    for (int i = 0; i < count; ++i) {
        cJSON* item = cJSON_GetArrayItem(data, i);
        NewsItem ni;
        cJSON* title = cJSON_GetObjectItem(item, "title");
        cJSON* summary = cJSON_GetObjectItem(item, "description");  // 富途用 description
        cJSON* pub_time = cJSON_GetObjectItem(item, "publish_time");
        cJSON* url = cJSON_GetObjectItem(item, "url");

        if (cJSON_IsString(title)) ni.title = title->valuestring;
        if (cJSON_IsString(summary)) ni.summary = summary->valuestring;
        if (cJSON_IsNumber(pub_time)) ni.publish_time = pub_time->valueint;
        if (cJSON_IsString(url)) ni.url = url->valuestring;

        if (!ni.title.empty()) {
            out_items->push_back(std::move(ni));
        }
    }

    cJSON_Delete(root);
    return true;
}

void FinanceNewsClient::MergeAndDedup(std::vector<NewsItem>* items) {
    // 按时间倒序
    std::sort(items->begin(), items->end(),
              [](const NewsItem& a, const NewsItem& b) {
                  return a.publish_time > b.publish_time;
              });

    // 简单去重：title + url 哈希
    std::vector<uint32_t> seen;
    seen.reserve(items->size());
    size_t write_idx = 0;
    for (size_t i = 0; i < items->size(); ++i) {
        uint32_t h = SimpleHash((*items)[i].title + (*items)[i].url);
        bool dup = false;
        for (uint32_t s : seen) {
            if (s == h) { dup = true; break; }
        }
        if (!dup) {
            seen.push_back(h);
            if (write_idx != i) (*items)[write_idx] = std::move((*items)[i]);
            ++write_idx;
        }
    }
    items->resize(write_idx);
}

std::string FinanceNewsClient::UrlEncode(const std::string& str) {
    static const char* hex = "0123456789ABCDEF";
    std::ostringstream out;
    for (unsigned char c : str) {
        if (('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out << c;
        } else {
            out << '%' << hex[c >> 4] << hex[c & 0xF];
        }
    }
    return out.str();
}

uint32_t FinanceNewsClient::SimpleHash(const std::string& str) {
    uint32_t h = 2166136261u;
    for (unsigned char c : str) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

}  // namespace finance
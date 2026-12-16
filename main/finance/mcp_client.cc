#include "mcp_client.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <algorithm>
#include <sstream>

namespace finance {

static const char* TAG = "FinanceMcpClient";

// 单次响应上限：tools/list 的 JSON 可能上千行，但再大也不该进内存。
static constexpr size_t kMaxResponse = 64 * 1024;

McpHttpClient::McpHttpClient(const McpServerConfig& config) : config_(config) {
    main_url_ = config_.url;
}

McpHttpClient::~McpHttpClient() = default;

// POST JSON-RPC 到 MCP endpoint，返回响应体（去掉 SSE 包装）。
// 不能用 esp_http_client_perform：它会把响应体读进内部缓冲并丢掉，之后再 read 只剩空。
static bool PostJson(const std::string& url, const std::string& body, const std::string& api_key,
                     const std::string& tag, std::string* out_body, std::string* out_error) {
    esp_http_client_config_t http_config = {};
    http_config.url = url.c_str();
    http_config.method = HTTP_METHOD_POST;
    http_config.timeout_ms = 30000;
    http_config.crt_bundle_attach = esp_crt_bundle_attach;
    http_config.buffer_size = 8192;
    http_config.buffer_size_tx = 2048;
    http_config.user_agent = "XiaoZhi-Finance/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (!client) {
        *out_error = "Failed to init HTTP client";
        return false;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json, text/event-stream");
    // 服务器默认 gzip，设备侧没有解压，直接要明文
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    // 福耀 MCP 用 X-api-key 鉴权，Authorization: Bearer 会被当成没带 key
    if (!api_key.empty()) {
        esp_http_client_set_header(client, "X-api-key", api_key.c_str());
    }

    esp_err_t err = esp_http_client_open(client, body.length());
    if (err != ESP_OK) {
        *out_error = std::string("HTTP open failed: ") + esp_err_to_name(err);
        esp_http_client_cleanup(client);
        return false;
    }

    if (esp_http_client_write(client, body.data(), body.length()) != (int)body.length()) {
        *out_error = "HTTP write failed";
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "[%s] HTTP status %d", tag.c_str(), status);
        *out_error = "HTTP status: " + std::to_string(status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    std::string response;
    if (content_length > 0) {
        response.reserve(std::min<size_t>(content_length, kMaxResponse));
    }
    char buf[1024];
    int read;
    while (response.size() < kMaxResponse &&
           (read = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
        response.append(buf, read);
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (response.empty()) {
        *out_error = "Empty response";
        return false;
    }
    *out_body = std::move(response);
    return true;
}

// MCP 可能返回 text/event-stream：取出第一条 data: 的负载
static std::string ExtractJsonFromSSE(const std::string& sse_response) {
    size_t data_pos = sse_response.find("data: ");
    if (data_pos == std::string::npos) {
        return sse_response;
    }
    size_t start = data_pos + 6;
    size_t end = sse_response.find("\n\n", start);
    if (end == std::string::npos) {
        end = sse_response.length();
    }
    return sse_response.substr(start, end - start);
}

void McpHttpClient::ListTools(ToolListCallback callback) {
    ESP_LOGI(TAG, "[%s] Listing tools from %s", config_.name.c_str(), main_url_.c_str());

    std::string body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})";

    std::string response, error;
    connected_ = false;
    if (!PostJson(main_url_, body, config_.api_key, config_.name, &response, &error)) {
        last_error_ = error;
        callback({}, last_error_);
        return;
    }

    if (!ParseToolsList(ExtractJsonFromSSE(response))) {
        last_error_ = "Failed to parse tools/list response";
        callback({}, last_error_);
        return;
    }

    connected_ = true;
    last_error_.clear();
    callback(tools_, "");
}

void McpHttpClient::CallTool(const std::string& tool_name, const std::string& arguments_json,
                             ToolCallCallback callback) {
    if (!connected_) {
        callback("", "MCP client not connected");
        return;
    }

    std::ostringstream oss;
    oss << R"({"jsonrpc":"2.0","id":)" << (esp_random() % 1000000)
        << R"(,"method":"tools/call","params":{"name":")" << tool_name
        << R"(","arguments":)" << arguments_json << "}}";

    std::string response, error;
    if (!PostJson(main_url_, oss.str(), config_.api_key, config_.name, &response, &error)) {
        callback("", error);
        return;
    }
    callback(ExtractJsonFromSSE(response), "");
}

bool McpHttpClient::ParseToolsList(const std::string& json) {
    tools_.clear();

    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) {
        ESP_LOGE(TAG, "[%s] Failed to parse tools/list JSON", config_.name.c_str());
        return false;
    }

    bool ok = false;
    cJSON* result = cJSON_GetObjectItem(root, "result");
    cJSON* tools_array = result ? cJSON_GetObjectItem(result, "tools") : nullptr;
    if (cJSON_IsArray(tools_array)) {
        ok = true;
        int count = cJSON_GetArraySize(tools_array);
        for (int i = 0; i < count; ++i) {
            cJSON* tool = cJSON_GetArrayItem(tools_array, i);
            McpToolDef def;
            cJSON* name_item = cJSON_GetObjectItem(tool, "name");
            if (cJSON_IsString(name_item)) def.name = name_item->valuestring;
            cJSON* desc_item = cJSON_GetObjectItem(tool, "description");
            if (cJSON_IsString(desc_item)) def.description = desc_item->valuestring;
            cJSON* schema_item = cJSON_GetObjectItem(tool, "inputSchema");
            if (schema_item) {
                char* schema_str = cJSON_PrintUnformatted(schema_item);
                if (schema_str) {
                    def.input_schema = schema_str;
                    free(schema_str);
                }
            }
            if (!def.name.empty()) tools_.push_back(std::move(def));
        }
    } else {
        cJSON* err = cJSON_GetObjectItem(root, "error");
        cJSON* msg = err ? cJSON_GetObjectItem(err, "message") : nullptr;
        ESP_LOGE(TAG, "[%s] tools/list error: %s", config_.name.c_str(),
                 cJSON_IsString(msg) ? msg->valuestring : "no tools array");
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "[%s] Parsed %u tools", config_.name.c_str(), (unsigned)tools_.size());
    return ok;
}

}  // namespace finance

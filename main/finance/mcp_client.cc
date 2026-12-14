#include "mcp_client.h"
#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <cstring>
#include <sstream>
#include <algorithm>

namespace finance {

static const char* TAG = "FinanceMcpClient";

McpHttpClient::McpHttpClient(const McpServerConfig& config) : config_(config) {
    // Longbridge has two endpoints: /agent for auth, main URL for tools
    if (config_.use_longbridge_auth) {
        // Remove trailing slash
        std::string base_url = config_.url;
        while (!base_url.empty() && base_url.back() == '/') {
            base_url.pop_back();
        }
        main_url_ = base_url;
        agent_url_ = base_url + "/agent";
    } else {
        main_url_ = config_.url;
        agent_url_ = "";
    }
}

McpHttpClient::~McpHttpClient() = default;

void McpHttpClient::ListTools(ToolListCallback callback) {
    ESP_LOGI(TAG, "[%s] Listing tools from %s", config_.name.c_str(), main_url_.c_str());
    
    std::string params = R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})";
    DoRequest(main_url_, params, "Bearer " + bearer_token_, [this, callback](const std::string& resp, const std::string& err) {
        if (!err.empty()) {
            connected_ = false;
            last_error_ = err;
            callback({}, err);
            return;
        }
        ParseToolsList(resp);
        connected_ = true;
        last_error_.clear();
        callback(tools_, "");
    });
}

void McpHttpClient::CallTool(const std::string& tool_name, const std::string& arguments_json, ToolCallCallback callback) {
    if (!connected_) {
        callback("", "MCP client not connected");
        return;
    }
    
    std::ostringstream oss;
    oss << R"({"jsonrpc":"2.0","id":)" << (esp_random() % 1000000) << R"(,"method":"tools/call","params":{"name":")" 
        << tool_name << R"(","arguments":)" << arguments_json << "}}";
    
    DoRequest(main_url_, oss.str(), "Bearer " + bearer_token_, [callback](const std::string& resp, const std::string& err) {
        if (!err.empty()) {
            callback("", err);
            return;
        }
        callback(resp, "");
    });
}

void McpHttpClient::AuthenticateWithCode(const std::string& auth_code, AuthCallback callback) {
    if (!config_.use_longbridge_auth || agent_url_.empty()) {
        callback("", "Not a Longbridge auth-enabled client");
        return;
    }
    
    ESP_LOGI(TAG, "[%s] Authenticating with auth code", config_.name.c_str());
    
    // Call authenticate tool on /agent endpoint
    std::ostringstream oss;
    oss << R"({"jsonrpc":"2.0","id":)" << (esp_random() % 1000000) << R"(,"method":"tools/call","params":{"name":"authenticate","arguments":{"auth_code":")" 
        << auth_code << R"("}}})";
    
    // Use the agent URL with no auth header (unauthorized connection allowed)
    DoRequest(agent_url_, oss.str(), "", [this, callback](const std::string& resp, const std::string& err) {
        if (!err.empty()) {
            callback("", err);
            return;
        }
        ParseAuthResponse(resp);
        if (!bearer_token_.empty()) {
            connected_ = true;
            callback(bearer_token_, "");
        } else {
            callback("", "Failed to extract bearer token from auth response");
        }
    });
}

void McpHttpClient::DoRequest(const std::string& url, const std::string& body, const std::string& auth_header,
                              std::function<void(const std::string&, const std::string&)> callback) {
    esp_http_client_config_t http_config = {};
    http_config.url = url.c_str();
    http_config.method = HTTP_METHOD_POST;
    http_config.timeout_ms = 30000;
    http_config.crt_bundle_attach = esp_crt_bundle_attach;
    http_config.buffer_size = 16384;
    http_config.buffer_size_tx = 4096;
    http_config.skip_cert_common_name_check = true;
    http_config.disable_auto_redirect = true;
    
    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (!client) {
        callback("", "Failed to init HTTP client");
        return;
    }
    
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json, text/event-stream");
    
    // Set auth header if provided
    if (!auth_header.empty()) {
        esp_http_client_set_header(client, "Authorization", auth_header.c_str());
    }
    
    esp_http_client_set_post_field(client, body.c_str(), body.length());
    
    esp_err_t err = esp_http_client_open(client, body.length());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[%s] HTTP open failed: %s", config_.name.c_str(), esp_err_to_name(err));
        esp_http_client_cleanup(client);
        callback("", "HTTP open failed: " + std::string(esp_err_to_name(err)));
        return;
    }
    
    int status = esp_http_client_get_status_code(client);
    
    // Check for Mcp-Session-Id header
    char* session_ptr = nullptr;
    if (esp_http_client_get_header(client, "Mcp-Session-Id", &session_ptr) == ESP_OK) {
        if (session_ptr) {
            session_id_ = session_ptr;
            ESP_LOGD(TAG, "[%s] Got session ID: %s", config_.name.c_str(), session_id_.c_str());
        }
    }
    
    if (status != 200) {
        ESP_LOGE(TAG, "[%s] HTTP error status: %d", config_.name.c_str(), status);
        esp_http_client_cleanup(client);
        callback("", "HTTP status: " + std::to_string(status));
        return;
    }
    
    std::string response;
    constexpr size_t kMaxResponse = 64 * 1024;
    char buffer[1024];
    int read;
    while (response.size() < kMaxResponse && (read = esp_http_client_read(client, buffer, sizeof(buffer))) > 0) {
        if (response.size() + read > kMaxResponse) {
            read = kMaxResponse - response.size();
        }
        response.append(buffer, read);
    }
    
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    
    std::string json_response = ExtractJsonFromSSE(response);
    callback(json_response, "");
}

std::string McpHttpClient::ExtractJsonFromSSE(const std::string& sse_response) {
    size_t data_pos = sse_response.find("data: ");
    if (data_pos != std::string::npos) {
        size_t start = data_pos + 6;
        size_t end = sse_response.find("\n\n", start);
        if (end == std::string::npos) end = sse_response.length();
        return sse_response.substr(start, end - start);
    }
    return sse_response;
}

void McpHttpClient::ParseToolsList(const std::string& json) {
    tools_.clear();
    
    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) {
        ESP_LOGE(TAG, "[%s] Failed to parse tools list JSON", config_.name.c_str());
        return;
    }
    
    cJSON* result = cJSON_GetObjectItem(root, "result");
    if (!result) {
        ESP_LOGE(TAG, "[%s] No result in tools list response", config_.name.c_str());
        cJSON_Delete(root);
        return;
    }
    
    cJSON* tools_array = cJSON_GetObjectItem(result, "tools");
    if (!tools_array || !cJSON_IsArray(tools_array)) {
        ESP_LOGE(TAG, "[%s] No tools array in result", config_.name.c_str());
        cJSON_Delete(root);
        return;
    }
    
    int count = cJSON_GetArraySize(tools_array);
    ESP_LOGI(TAG, "[%s] Found %d tools", config_.name.c_str(), count);
    
    for (int i = 0; i < count; ++i) {
        cJSON* tool = cJSON_GetArrayItem(tools_array, i);
        if (!tool) continue;
        
        McpToolDef def;
        cJSON* name = cJSON_GetObjectItem(tool, "name");
        cJSON* desc = cJSON_GetObjectItem(tool, "description");
        cJSON* schema = cJSON_GetObjectItem(tool, "inputSchema");
        
        if (name && cJSON_IsString(name)) def.name = name->valuestring;
        if (desc && cJSON_IsString(desc)) def.description = desc->valuestring;
        if (schema) {
            char* schema_str = cJSON_PrintUnformatted(schema);
            if (schema_str) {
                def.input_schema = schema_str;
                free(schema_str);
            }
        }
        
        if (!def.name.empty()) {
            tools_.push_back(std::move(def));
        }
    }
    
    cJSON_Delete(root);
}

void McpHttpClient::ParseAuthResponse(const std::string& json) {
    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) {
        ESP_LOGE(TAG, "[%s] Failed to parse auth response JSON", config_.name.c_str());
        return;
    }
    
    cJSON* result = cJSON_GetObjectItem(root, "result");
    if (result) {
        cJSON* content = cJSON_GetObjectItem(result, "content");
        if (content && cJSON_IsArray(content)) {
            cJSON* first = cJSON_GetArrayItem(content, 0);
            if (first) {
                cJSON* text = cJSON_GetObjectItem(first, "text");
                if (text && cJSON_IsString(text)) {
                    bearer_token_ = text->valuestring;
                    ESP_LOGI(TAG, "[%s] Got bearer token: %s...", config_.name.c_str(), 
                             bearer_token_.substr(0, std::min<size_t>(10, bearer_token_.size())).c_str());
                }
            }
        }
    }
    
    cJSON_Delete(root);
}

}  // namespace finance
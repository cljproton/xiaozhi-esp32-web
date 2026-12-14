#include "finance_api_handler.h"
#include "application.h"
#include "finance/mcp_manager.h"
#include "settings.h"
#include "web_auth.h"
#include "handler_registry.h"
#include <esp_log.h>
#include <cJSON.h>
#include <cstring>

extern const char finance_index_html_start[] asm("_binary_finance_index_html_start");
extern const char finance_index_html_end[] asm("_binary_finance_index_html_end");

namespace finance_api {

// static const char* TAG = "FinanceApiHandler";
// static const char* NVS_NAMESPACE = "finance_mcp";

static esp_err_t HandleFinancePage(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) {
        web_auth::RedirectToLogin(req, "/finance");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, finance_index_html_start,
                           finance_index_html_end - finance_index_html_start);
}

std::string ReadBody(httpd_req_t* req) {
    std::string body;
    int remaining = req->content_len;
    char buffer[512];
    while (remaining > 0) {
        int to_read = std::min(remaining, (int)sizeof(buffer));
        int read = httpd_req_recv(req, buffer, to_read);
        if (read <= 0) break;
        body.append(buffer, read);
        remaining -= read;
    }
    return body;
}

esp_err_t SendJson(httpd_req_t* req, cJSON* json) {
    char* str = cJSON_PrintUnformatted(json);
    if (!str) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, str);
    free(str);
    return err;
}

esp_err_t SendError(httpd_req_t* req, const char* status, const char* msg) {
    httpd_resp_set_status(req, status);
    cJSON* err = cJSON_CreateObject();
    cJSON_AddStringToObject(err, "error", msg);
    esp_err_t ret = SendJson(req, err);
    cJSON_Delete(err);
    return ret;
}

finance::McpManager* GetMcpManager() {
    return Application::GetInstance().GetFinanceMcpManager();
}

// 解析逗号分隔的工具列表
std::vector<std::string> ParseToolList(const std::string& str) {
    std::vector<std::string> tools;
    size_t start = 0;
    while (start < str.size()) {
        size_t comma = str.find(',', start);
        std::string tool = str.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        size_t first = tool.find_first_not_of(" \t");
        size_t last = tool.find_last_not_of(" \t");
        if (first != std::string::npos) {
            tool = tool.substr(first, last - first + 1);
            if (!tool.empty()) tools.push_back(tool);
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return tools;
}

// 工具列表转字符串
[[maybe_unused]] static std::string ToolsToString(const std::vector<std::string>& tools) {
    std::string result;
    for (size_t i = 0; i < tools.size(); ++i) {
        if (i > 0) result += ",";
        result += tools[i];
    }
    return result;
}

// GET /api/finance/config - 读取配置
static esp_err_t HandleConfigGet(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    cJSON* root = cJSON_CreateObject();
    
    // API Key 状态（脱敏）
    cJSON* key_obj = cJSON_CreateObject();
    Settings settings("finance", false);
    std::string api_key = settings.GetString("api_key", "");
    cJSON_AddBoolToObject(key_obj, "configured", !api_key.empty());
    if (!api_key.empty()) {
        // 只显示后 4 位
        cJSON_AddStringToObject(key_obj, "masked", ("****" + api_key.substr(api_key.length() > 4 ? api_key.length() - 4 : 0)).c_str());
    }
    cJSON_AddItemToObject(root, "api_key", key_obj);
    
    // 服务器配置
    cJSON* servers_arr = cJSON_CreateArray();
    for (const auto& config : mcp_manager->GetServerConfigs()) {
        cJSON* s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "id", config.id.c_str());
        cJSON_AddStringToObject(s, "name", config.name.c_str());
        cJSON_AddStringToObject(s, "url", config.url.c_str());
        cJSON_AddBoolToObject(s, "enabled", config.enabled);
        
        // 允许的工具
        std::string tools_str;
        for (size_t i = 0; i < config.allowed_tools.size(); ++i) {
            if (i > 0) tools_str += ",";
            tools_str += config.allowed_tools[i];
        }
        cJSON_AddStringToObject(s, "allowed_tools", tools_str.c_str());
        
        cJSON_AddItemToArray(servers_arr, s);
    }
    cJSON_AddItemToObject(root, "servers", servers_arr);
    
    // 缓存配置（可扩展）
    cJSON* cache_obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(cache_obj, "ticker_ttl_hours", 12);
    cJSON_AddNumberToObject(cache_obj, "snapshot_ttl_seconds", 30);
    cJSON_AddItemToObject(root, "cache", cache_obj);
    
    return SendJson(req, root);
}

// POST /api/finance/config - 写入配置
static esp_err_t HandleConfigPost(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    std::string body = ReadBody(req);
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return SendError(req, "400 Bad Request", "invalid JSON");
    
    auto cleanup = [&root]() { cJSON_Delete(root); };
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        cleanup();
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    // API Key
    cJSON* key_item = cJSON_GetObjectItem(root, "api_key");
    if (cJSON_IsString(key_item) && key_item->valuestring) {
        std::string new_key = key_item->valuestring;
        Settings settings("finance", true);
        settings.SetString("api_key", new_key);
        mcp_manager->Initialize(new_key);
    }
    
    // 服务器配置
    cJSON* servers_item = cJSON_GetObjectItem(root, "servers");
    if (cJSON_IsArray(servers_item)) {
        int count = cJSON_GetArraySize(servers_item);
        for (int i = 0; i < count; ++i) {
            cJSON* s = cJSON_GetArrayItem(servers_item, i);
            cJSON* id_item = cJSON_GetObjectItem(s, "id");
            cJSON* enabled_item = cJSON_GetObjectItem(s, "enabled");
            cJSON* tools_item = cJSON_GetObjectItem(s, "allowed_tools");
            
            if (!cJSON_IsString(id_item) || !id_item->valuestring) continue;
            
            std::string server_id = id_item->valuestring;
            if (cJSON_IsBool(enabled_item)) {
                mcp_manager->SetServerEnabled(server_id, cJSON_IsTrue(enabled_item));
            }
            if (cJSON_IsString(tools_item) && tools_item->valuestring) {
                std::string tools_str = tools_item->valuestring;
                mcp_manager->SetAllowedTools(server_id, ParseToolList(tools_str));
            }
        }
    }
    
    cleanup();
    cJSON* ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    return SendJson(req, ok);
}

// POST /api/finance/test - 测试工具调用
static esp_err_t HandleTest(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    std::string body = ReadBody(req);
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return SendError(req, "400 Bad Request", "invalid JSON");
    
    auto cleanup = [&root]() { cJSON_Delete(root); };
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        cleanup();
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    cJSON* tool_item = cJSON_GetObjectItem(root, "tool");
    cJSON* args_item = cJSON_GetObjectItem(root, "arguments");
    
    if (!cJSON_IsString(tool_item) || !tool_item->valuestring) {
        cleanup();
        return SendError(req, "400 Bad Request", "tool name required");
    }
    
    std::string tool_name = tool_item->valuestring;
    std::string args_json = args_item ? cJSON_PrintUnformatted(args_item) : "{}";
    
    cleanup();
    cJSON* result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "tool", tool_name.c_str());
    cJSON_AddStringToObject(result, "arguments", args_json.c_str());
    cJSON_AddStringToObject(result, "note", "Test endpoint - actual tool call via MCP server");
    return SendJson(req, result);
}

// POST /api/finance/cache/clear - 清除缓存
static esp_err_t HandleCacheClear(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    // TODO: 实现缓存清除
    cJSON* ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "message", "Cache cleared (stub)");
    return SendJson(req, ok);
}

// GET /api/finance/status - 获取状态
static esp_err_t HandleStatus(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    cJSON* root = cJSON_CreateObject();
    
    cJSON* servers_arr = cJSON_CreateArray();
    for (const auto& config : mcp_manager->GetServerConfigs()) {
        cJSON* s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "id", config.id.c_str());
        cJSON_AddStringToObject(s, "name", config.name.c_str());
        cJSON_AddBoolToObject(s, "enabled", config.enabled);
        cJSON_AddNumberToObject(s, "tool_count", 0); // TODO: 实际工具数
        cJSON_AddItemToArray(servers_arr, s);
    }
    cJSON_AddItemToObject(root, "servers", servers_arr);
    
    Settings settings("finance", false);
    std::string api_key = settings.GetString("api_key", "");
    cJSON_AddBoolToObject(root, "api_key_configured", !api_key.empty());
    
    return SendJson(req, root);
}

// POST /api/finance/longbridge/auth - 长桥授权码认证
static esp_err_t HandleLongbridgeAuth(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    std::string body = ReadBody(req);
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return SendError(req, "400 Bad Request", "invalid JSON");
    
    auto cleanup = [&root]() { cJSON_Delete(root); };
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        cleanup();
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    cJSON* server_item = cJSON_GetObjectItem(root, "server_id");
    cJSON* code_item = cJSON_GetObjectItem(root, "auth_code");
    
    if (!cJSON_IsString(server_item) || !server_item->valuestring) {
        cleanup();
        return SendError(req, "400 Bad Request", "server_id required");
    }
    if (!cJSON_IsString(code_item) || !code_item->valuestring) {
        cleanup();
        return SendError(req, "400 Bad Request", "auth_code required");
    }
    
    std::string server_id = server_item->valuestring;
    std::string auth_code = code_item->valuestring;
    
    // 同步等待认证完成（简化版，实际应异步）
    struct AuthResult { bool done = false; std::string error; };
    auto result = std::make_shared<AuthResult>();
    mcp_manager->AuthenticateLongbridge(server_id, auth_code, [result, server_id](const std::string& returned_server_id, bool success, const std::string& error) {
        result->done = true;
        if (!success) {
            result->error = error;
        }
    });
    
    // 简单轮询等待（最多 10 秒）
    int wait_count = 0;
    while (!result->done && wait_count < 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
        wait_count++;
    }
    
    cleanup();
    
    if (!result->done) {
        return SendError(req, "500 Internal Server Error", "Authentication timeout");
    }
    
    if (!result->error.empty()) {
        return SendError(req, "400 Bad Request", result->error.c_str());
    }
    
    cJSON* result_json = cJSON_CreateObject();
    cJSON_AddBoolToObject(result_json, "ok", true);
    cJSON_AddStringToObject(result_json, "message", "Longbridge authentication successful");
    return SendJson(req, result_json);
}

// GET /api/finance/longbridge/status - 长桥认证状态
static esp_err_t HandleLongbridgeStatus(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    auto* mcp_manager = GetMcpManager();
    if (!mcp_manager) {
        return SendError(req, "500 Internal Server Error", "MCP manager not initialized");
    }
    
    cJSON* root = cJSON_CreateObject();
    
    for (const auto& config : mcp_manager->GetServerConfigs()) {
        if (config.id == "longbridge" || config.use_longbridge_auth) {
            cJSON* s = cJSON_CreateObject();
            cJSON_AddStringToObject(s, "id", config.id.c_str());
            cJSON_AddBoolToObject(s, "use_longbridge_auth", config.use_longbridge_auth);
            cJSON_AddBoolToObject(s, "has_bearer_token", !config.bearer_token.empty());
            cJSON_AddBoolToObject(s, "has_auth_code", !config.longbridge_auth_code.empty());
            if (!config.bearer_token.empty()) {
                // 只显示后 4 位
                std::string masked = "****" + config.bearer_token.substr(config.bearer_token.length() > 4 ? config.bearer_token.length() - 4 : 0);
                cJSON_AddStringToObject(s, "bearer_token_masked", masked.c_str());
            }
            cJSON_AddItemToObject(root, "longbridge", s);
            break;
        }
    }
    
    return SendJson(req, root);
}

// 注册所有处理器
static void RegisterHandlersInternal(HandlerRegistry& registry) {
    registry.Register({"/finance", HTTP_GET, HandleFinancePage, nullptr}, "Finance page");
    registry.Register({"/api/finance/config", HTTP_GET, HandleConfigGet, nullptr}, "Finance config get");
    registry.Register({"/api/finance/config", HTTP_POST, HandleConfigPost, nullptr}, "Finance config post");
    registry.Register({"/api/finance/test", HTTP_POST, HandleTest, nullptr}, "Finance test");
    registry.Register({"/api/finance/cache/clear", HTTP_POST, HandleCacheClear, nullptr}, "Finance cache clear");
    registry.Register({"/api/finance/status", HTTP_GET, HandleStatus, nullptr}, "Finance status");
    registry.Register({"/api/finance/longbridge/auth", HTTP_POST, HandleLongbridgeAuth, nullptr}, "Finance longbridge auth");
    registry.Register({"/api/finance/longbridge/status", HTTP_GET, HandleLongbridgeStatus, nullptr}, "Finance longbridge status");
    
    ESP_LOGI("FinanceApiHandler", "Registered 8 finance API handlers");
}

}  // namespace finance_api

void finance_api::RegisterHandlers(HandlerRegistry& registry) {
    finance_api::RegisterHandlersInternal(registry);
}
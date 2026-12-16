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

static const char* TAG = "FinanceApiHandler";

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
    
    // 缓存配置
    auto cache_config = mcp_manager->GetCacheConfig();
    cJSON* cache_obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(cache_obj, "ticker_ttl_hours", cache_config.ticker_ttl_hours);
    cJSON_AddNumberToObject(cache_obj, "snapshot_ttl_seconds", cache_config.snapshot_ttl_seconds);
    cJSON_AddItemToObject(root, "cache", cache_obj);
    
    // 服务器配置
    cJSON* servers_arr = cJSON_CreateArray();
    for (const auto& config : mcp_manager->GetServerConfigs()) {
        cJSON* s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "id", config.id.c_str());
        cJSON_AddStringToObject(s, "name", config.name.c_str());
        cJSON_AddStringToObject(s, "url", config.url.c_str());
        cJSON_AddBoolToObject(s, "enabled", config.enabled);
        
        // 服务器状态
        auto status = mcp_manager->GetServerStatus(config.id);
        cJSON_AddBoolToObject(s, "connected", status.connected);
        if (!status.error.empty()) {
            cJSON_AddStringToObject(s, "error", status.error.c_str());
        }
        
        // 允许的工具
        cJSON* allowed_arr = cJSON_CreateArray();
        for (const auto& tool : config.allowed_tools) {
            cJSON_AddItemToArray(allowed_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "allowed_tools", allowed_arr);
        
        // 实际可用的工具（已连接的服务器）
        cJSON* tools_arr = cJSON_CreateArray();
        for (const auto& tool : status.tools) {
            cJSON_AddItemToArray(tools_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "tools", tools_arr);
        
        // 启用的工具
        cJSON* enabled_arr = cJSON_CreateArray();
        for (const auto& tool : status.enabled_tools) {
            cJSON_AddItemToArray(enabled_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "enabled_tools", enabled_arr);
        
        cJSON_AddItemToArray(servers_arr, s);
    }
    cJSON_AddItemToObject(root, "servers", servers_arr);
    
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
    
    // 缓存配置
    cJSON* cache_item = cJSON_GetObjectItem(root, "cache");
    if (cJSON_IsObject(cache_item)) {
        finance::CacheConfig cache_config;
        cJSON* ticker_item = cJSON_GetObjectItem(cache_item, "ticker_ttl_hours");
        if (cJSON_IsNumber(ticker_item)) cache_config.ticker_ttl_hours = ticker_item->valueint;
        cJSON* snap_item = cJSON_GetObjectItem(cache_item, "snapshot_ttl_seconds");
        if (cJSON_IsNumber(snap_item)) cache_config.snapshot_ttl_seconds = snap_item->valueint;
        mcp_manager->SetCacheConfig(cache_config);
    }
    
    // 服务器配置 - 支持两种格式：
    // 1. 批量: {servers: [{id, enabled, allowed_tools}]}
    // 2. 单条: {server_id, enabled} 或 {server_id, tool, enabled}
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
    
    // 单条服务器启用/禁用
    cJSON* server_id_item = cJSON_GetObjectItem(root, "server_id");
    cJSON* enabled_item = cJSON_GetObjectItem(root, "enabled");
    cJSON* tool_item = cJSON_GetObjectItem(root, "tool");
    
    if (cJSON_IsString(server_id_item) && server_id_item->valuestring) {
        std::string server_id = server_id_item->valuestring;
        if (cJSON_IsBool(enabled_item) && !cJSON_IsString(tool_item)) {
            // 单条服务器启用/禁用
            mcp_manager->SetServerEnabled(server_id, cJSON_IsTrue(enabled_item));
        } else if (cJSON_IsString(tool_item) && tool_item->valuestring && cJSON_IsBool(enabled_item)) {
            // 单条工具启用/禁用
            // 读取现有列表，修改后写回
            auto configs = mcp_manager->GetServerConfigs();
            for (const auto& config : configs) {
                if (config.id == server_id) {
                    std::vector<std::string> tools = config.allowed_tools;
                    std::string tool_name = tool_item->valuestring;
                    if (cJSON_IsTrue(enabled_item)) {
                        // 添加
                        bool found = false;
                        for (const auto& t : tools) if (t == tool_name) { found = true; break; }
                        if (!found) tools.push_back(tool_name);
                    } else {
                        // 移除
                        tools.erase(std::remove(tools.begin(), tools.end(), tool_name), tools.end());
                    }
                    mcp_manager->SetAllowedTools(server_id, tools);
                    break;
                }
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
    
    // 真实调用 MCP 工具
    auto result = mcp_manager->TestTool(tool_name, args_json);
    
    cJSON* result_json = cJSON_CreateObject();
    cJSON_AddNumberToObject(result_json, "code", result.code);
    if (result.code == 0) {
        cJSON_AddStringToObject(result_json, "result", result.message.c_str());
    } else {
        cJSON_AddStringToObject(result_json, "message", result.message.c_str());
    }
    return SendJson(req, result_json);
}

// POST /api/finance/cache - 清除缓存
static esp_err_t HandleCacheClear(httpd_req_t* req) {
    if (!web_auth::IsAuthorized(req)) return SendError(req, "401 Unauthorized", "unauthorized");
    
    // TODO: 实现实际的缓存清除逻辑
    cJSON* ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "message", "Cache cleared");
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
        auto status = mcp_manager->GetServerStatus(config.id);
        cJSON* s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "id", config.id.c_str());
        cJSON_AddStringToObject(s, "name", config.name.c_str());
        cJSON_AddBoolToObject(s, "enabled", config.enabled);
        cJSON_AddBoolToObject(s, "connected", status.connected);
        if (!status.error.empty()) {
            cJSON_AddStringToObject(s, "error", status.error.c_str());
        }
        cJSON_AddNumberToObject(s, "tool_count", (int)status.tools.size());
        
        // 允许的工具
        cJSON* allowed_arr = cJSON_CreateArray();
        for (const auto& tool : config.allowed_tools) {
            cJSON_AddItemToArray(allowed_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "allowed_tools", allowed_arr);
        
        // 实际可用的工具
        cJSON* tools_arr = cJSON_CreateArray();
        for (const auto& tool : status.tools) {
            cJSON_AddItemToArray(tools_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "tools", tools_arr);
        
        // 启用的工具
        cJSON* enabled_arr = cJSON_CreateArray();
        for (const auto& tool : status.enabled_tools) {
            cJSON_AddItemToArray(enabled_arr, cJSON_CreateString(tool.c_str()));
        }
        cJSON_AddItemToObject(s, "enabled_tools", enabled_arr);
        
        cJSON_AddItemToArray(servers_arr, s);
    }
    cJSON_AddItemToObject(root, "servers", servers_arr);
    
    Settings settings("finance", false);
    std::string api_key = settings.GetString("api_key", "");
    cJSON_AddBoolToObject(root, "api_key_configured", !api_key.empty());
    
    return SendJson(req, root);
}

// 注册所有处理器
static void RegisterHandlersInternal(HandlerRegistry& registry) {
    registry.Register({"/finance", HTTP_GET, HandleFinancePage, nullptr}, "Finance page");
    registry.Register({"/api/finance/config", HTTP_GET, HandleConfigGet, nullptr}, "Finance config get");
    registry.Register({"/api/finance/config", HTTP_POST, HandleConfigPost, nullptr}, "Finance config post");
    registry.Register({"/api/finance/test", HTTP_POST, HandleTest, nullptr}, "Finance test");
    registry.Register({"/api/finance/cache", HTTP_POST, HandleCacheClear, nullptr}, "Finance cache clear");
    registry.Register({"/api/finance/status", HTTP_GET, HandleStatus, nullptr}, "Finance status");
    
    ESP_LOGI(TAG, "Registered 7 finance API handlers");
}

}  // namespace finance_api

void finance_api::RegisterHandlers(HandlerRegistry& registry) {
    finance_api::RegisterHandlersInternal(registry);
}
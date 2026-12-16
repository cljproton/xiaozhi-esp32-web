#include "mcp_manager.h"
#include "mcp_server.h"
#include "settings.h"
#include <esp_log.h>
#include <esp_random.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <algorithm>
#include <functional>

namespace finance {

static const char* TAG = "FinanceMcpManager";
static const char* NVS_NAMESPACE = "finance_mcp";

namespace {

struct OffStackJob {
    std::function<void()> run;
    SemaphoreHandle_t done;
};

void OffStackTask(void* arg) {
    auto* job = static_cast<OffStackJob*>(arg);
    job->run();
    xSemaphoreGive(job->done);
    vTaskDelete(nullptr);
}

// TLS 握手要 10KB 以上的栈，而 httpd 任务只有 4KB，内部 RAM 又要留给音频解码：
// 把调用挪到 PSRAM 栈的临时任务上，调用方阻塞等它跑完。
void RunOffStack(std::function<void()> run) {
    OffStackJob job{std::move(run), xSemaphoreCreateBinary()};
    if (xTaskCreateWithCaps(OffStackTask, "mcp_call", 16384, &job, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreate(OffStackTask, "mcp_call", 16384, &job, 4, nullptr);
    }
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
}

}  // namespace

McpManager::McpManager(McpServer& mcp_server) : mcp_server_(mcp_server) {
    LoadDefaultConfigs();
}

McpManager::~McpManager() {
    for (const auto& config : server_configs_) {
        UnregisterProxyTools(config.id);
    }
}

void McpManager::LoadDefaultConfigs() {
    server_configs_ = {
        {"a-share", "A股行情", "https://fuyao.aicubes.cn/mcp/a-share", false, {}},
        {"a-share-index", "指数与板块", "https://fuyao.aicubes.cn/mcp/a-share-index", false, {}},
        {"meta", "标的元数据", "https://fuyao.aicubes.cn/mcp/meta", false, {}},
        {"fund", "公募基金", "https://fuyao.aicubes.cn/mcp/fund", false, {}},
        {"futures", "期货", "https://fuyao.aicubes.cn/mcp/futures", false, {}},
        {"options", "期权", "https://fuyao.aicubes.cn/mcp/options", false, {}},
    };
    LoadFromNVS();
}

// NVS key helpers - max 15 chars for NVS keys
static std::string NvsKey(const std::string& server_id, const std::string& suffix) {
    // Use first 8 chars of server_id + '_' + suffix (max 15 total)
    std::string short_id = server_id.substr(0, std::min<size_t>(server_id.length(), 8));
    return short_id + "_" + suffix;
}

// Old NVS key names (before fix for max 15 char limit)
static std::string OldNvsKey(const std::string& server_id, const std::string& suffix) {
    return server_id + "_" + suffix;
}

void McpManager::LoadFromNVS() {
    Settings settings(NVS_NAMESPACE, false);
    // API Key 与 /api/finance/config 共用 finance 命名空间，避免两处各存一份
    api_key_ = Settings("finance", false).GetString("api_key", "");
    
    // Migrate old NVS keys (longer than 15 chars) to new short keys
    Settings settings_rw(NVS_NAMESPACE, true);
    bool migrated = false;
    
    for (auto& config : server_configs_) {
        // Read old keys if they exist, write to new keys
        std::string old_en = OldNvsKey(config.id, "enabled");
        std::string old_tl = OldNvsKey(config.id, "tools");
        
        std::string new_en = NvsKey(config.id, "en");
        std::string new_tl = NvsKey(config.id, "tl");
        
        // Check if old key exists and new key doesn't
        // Check if old key exists
        size_t len = 0;
        bool old_exists = false;
        if (nvs_get_str(settings_rw.GetHandle(), old_en.c_str(), nullptr, &len) == ESP_OK && len > 0) {
            old_exists = true;
        }
        
        if (old_exists) {
            // Migrate enabled
            bool val = settings.GetBool(old_en, config.enabled);
            settings_rw.SetBool(new_en, val);
            
            // Migrate tools
            std::string str_val = settings.GetString(old_tl, "");
            settings_rw.SetString(new_tl, str_val);
            
            migrated = true;
            ESP_LOGI(TAG, "Migrated NVS keys for %s: old->new", config.id.c_str());
        }
    }
    
    if (migrated) {
        // Clear old keys
        for (const auto& config : server_configs_) {
            settings_rw.EraseKey(OldNvsKey(config.id, "enabled"));
            settings_rw.EraseKey(OldNvsKey(config.id, "tools"));
        }
        ESP_LOGI(TAG, "NVS migration complete, old keys removed");
    }
    
    // Now load using new short keys
    for (auto& config : server_configs_) {
        config.enabled = settings.GetBool(NvsKey(config.id, "en"), config.enabled);
        
        std::string allowed = settings.GetString(NvsKey(config.id, "tl"), "");
        if (!allowed.empty()) {
            config.allowed_tools.clear();
            size_t start = 0;
            while (start < allowed.size()) {
                size_t comma = allowed.find(',', start);
                std::string tool = allowed.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!tool.empty()) config.allowed_tools.push_back(tool);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }
    }
    // 缓存配置
    cache_config_.ticker_ttl_hours = settings.GetInt("cache_tick_ttl", 12);
    cache_config_.snapshot_ttl_seconds = settings.GetInt("cache_snap_ttl", 30);
}

void McpManager::SaveToNVS() {
    Settings settings(NVS_NAMESPACE, true);
    
    for (const auto& config : server_configs_) {
        settings.SetBool(NvsKey(config.id, "en"), config.enabled);
        
        std::string allowed;
        for (size_t i = 0; i < config.allowed_tools.size(); ++i) {
            if (i > 0) allowed += ",";
            allowed += config.allowed_tools[i];
        }
        settings.SetString(NvsKey(config.id, "tl"), allowed);
    }
    
    // 缓存配置
    settings.SetInt("cache_tick_ttl", cache_config_.ticker_ttl_hours);
    settings.SetInt("cache_snap_ttl", cache_config_.snapshot_ttl_seconds);
}

void McpManager::Initialize(const std::string& api_key) {
    if (!api_key.empty()) {
        api_key_ = api_key;
    }
    
    if (api_key_.empty()) {
        ESP_LOGW(TAG, "No API key configured, MCP clients will not connect");
        return;
    }

    RunOffStack([this] { RefreshAll(); });
}

void McpManager::SetServerEnabled(const std::string& server_id, bool enabled) {
    for (auto& config : server_configs_) {
        if (config.id == server_id) {
            bool was_enabled = config.enabled;
            config.enabled = enabled;
            
            if (enabled && !was_enabled) {
                if (api_key_.empty()) {
                    ESP_LOGW(TAG, "Cannot enable %s: no API key", server_id.c_str());
                    config.enabled = false;
                    return;
                }
                RunOffStack([this] { RefreshAll(); });
            } else if (!enabled && was_enabled) {
                UnregisterProxyTools(server_id);
            }
            
            SaveToNVS();
            return;
        }
    }
}

void McpManager::SetAllowedTools(const std::string& server_id, const std::vector<std::string>& tools) {
    for (auto& config : server_configs_) {
        if (config.id == server_id) {
            config.allowed_tools = tools;
            SaveToNVS();
            UnregisterProxyTools(server_id);
            for (auto& client : clients_) {
                if (client->GetServerId() == server_id && client->IsConnected()) {
                    RegisterProxyTools(client.get(), config);
                    break;
                }
            }
            if (tools_changed_cb_) tools_changed_cb_();
            return;
        }
    }
}

std::vector<McpServerEntry> McpManager::GetServerConfigs() const {
    return server_configs_;
}

void McpManager::RefreshAll() {
    if (api_key_.empty()) {
        ESP_LOGW(TAG, "No API key configured, skipping refresh");
        return;
    }
    
    for (const auto& config : server_configs_) {
        UnregisterProxyTools(config.id);
    }
    clients_.clear();
    
    for (const auto& config : server_configs_) {
        if (!config.enabled) continue;
        
        finance::McpServerConfig client_config;
        client_config.name = config.id;
        client_config.url = config.url;
        client_config.api_key = api_key_;
        client_config.enabled = true;
        
        auto client = std::make_unique<McpHttpClient>(client_config);
        auto* client_ptr = client.get();
        
        client->ListTools([this, config, client_ptr](const std::vector<McpToolDef>& tools, const std::string& error) {
            if (!error.empty()) {
                ESP_LOGE(TAG, "[%s] Failed to list tools: %s", config.id.c_str(), error.c_str());
                if (status_cb_) status_cb_(config.id, false, error);
                return;
            }
            RegisterProxyTools(client_ptr, config);
            if (status_cb_) status_cb_(config.id, true, "");
            if (tools_changed_cb_) tools_changed_cb_();
        });
        clients_.push_back(std::move(client));
    }
}

std::string McpManager::SanitizeToolName(const std::string& server_id, const std::string& tool_name) {
    return "finance_" + server_id + "_" + tool_name;
}

void McpManager::RegisterProxyTools(McpHttpClient* client, const McpServerEntry& config) {
    if (!client || !client->IsConnected()) return;

    // 只注册白名单里的工具：云端 MCP 只接受 32 个工具，把上百个代理工具全塞进去
    // 会被截断并在设备上弹“工具数量已达上限”。空白名单 = 一个都不注册。
    if (config.allowed_tools.empty()) {
        ESP_LOGI(TAG, "[%s] no whitelisted tools, nothing registered", config.id.c_str());
        return;
    }

    const auto& tools = client->GetTools();
    for (const auto& tool_def : tools) {
        bool allowed = false;
        for (const auto& allowed_tool : config.allowed_tools) {
            if (allowed_tool == tool_def.name) {
                allowed = true;
                break;
            }
        }
        if (!allowed) continue;
        
        std::string proxy_name = SanitizeToolName(config.id, tool_def.name);
        
        auto callback = [client, tool_name = tool_def.name, proxy_name](const PropertyList& args) -> ToolResult {
            std::string args_json = args.to_json();
            
            std::string result;
            std::string error;
            // 调用方可能是 MQTT/httpd 任务，栈都不够 TLS 握手
            RunOffStack([&] {
                client->CallTool(tool_name, args_json,
                                 [&result, &error](const std::string& r, const std::string& e) {
                                     result = r;
                                     error = e;
                                 });
            });
            if (!error.empty()) {
                return std::unexpected("MCP error: " + error);
            }
            
            cJSON* resp = cJSON_Parse(result.c_str());
            if (!resp) return std::unexpected("Failed to parse MCP response");
            
            cJSON* resp_result = cJSON_GetObjectItem(resp, "result");
            cJSON* resp_error = cJSON_GetObjectItem(resp, "error");
            
            if (resp_error) {
                std::string err_msg = "MCP tool error";
                cJSON* msg = cJSON_GetObjectItem(resp_error, "message");
                if (msg && cJSON_IsString(msg)) err_msg += ": " + std::string(msg->valuestring);
                cJSON_Delete(resp);
                return std::unexpected(err_msg);
            }
            
            if (resp_result) {
                char* result_str = cJSON_PrintUnformatted(resp_result);
                std::string ret = result_str ? result_str : "{}";
                free(result_str);
                cJSON_Delete(resp);
                return ret;
            }
            
            cJSON_Delete(resp);
            return std::unexpected("No result in MCP response");
        };
        
        PropertyList props;
        mcp_server_.AddTool(proxy_name, tool_def.description, props, callback);
        ESP_LOGD(TAG, "Registered proxy tool: %s", proxy_name.c_str());
    }
}

void McpManager::UnregisterProxyTools(const std::string& server_id) {
    // 代理工具的回调捕获了 McpHttpClient 裸指针，必须先摘掉工具再销毁客户端
    mcp_server_.RemoveToolsWithPrefix("finance_" + server_id + "_");
}

std::vector<std::string> McpManager::GetServerTools(const std::string& server_id) const {
    for (const auto& client : clients_) {
        if (client->GetServerId() == server_id && client->IsConnected()) {
            const auto& tools = client->GetTools();
            std::vector<std::string> names;
            names.reserve(tools.size());
            for (const auto& t : tools) names.push_back(t.name);
            return names;
        }
    }
    return {};
}

finance::ServerStatus McpManager::GetServerStatus(const std::string& server_id) const {
    finance::ServerStatus status;
    for (const auto& client : clients_) {
        if (client->GetServerId() == server_id) {
            status.connected = client->IsConnected();
            status.error = client->GetLastError();
            if (client->IsConnected()) {
                const auto& tools = client->GetTools();
                status.tools.reserve(tools.size());
                for (const auto& t : tools) status.tools.push_back(t.name);
            }
            // enabled_tools 从配置中读取
            for (const auto& config : server_configs_) {
                if (config.id == server_id) {
                    status.enabled_tools = config.allowed_tools;
                    break;
                }
            }
            break;
        }
    }
    return status;
}

finance::ToolTestResult McpManager::TestTool(const std::string& tool_name, const std::string& arguments_json) {
    finance::ToolTestResult result;
    // 查找对应的 client
    std::string server_id, actual_tool;
    if (!ParseProxyToolName(tool_name, &server_id, &actual_tool)) {
        return {1, "Invalid tool name format: " + tool_name};
    }

    McpHttpClient* target_client = nullptr;
    for (auto& client : clients_) {
        if (client->GetServerId() == server_id && client->IsConnected()) {
            target_client = client.get();
            break;
        }
    }
    if (!target_client) {
        return {1, "Server not connected: " + server_id};
    }

    std::string tool_result, error;
    RunOffStack([&] {
        target_client->CallTool(actual_tool, arguments_json,
                                [&tool_result, &error](const std::string& r, const std::string& e) {
                                    tool_result = r;
                                    error = e;
                                });
    });
    if (!error.empty()) {
        return {1, "MCP error: " + error};
    }

    // 解析 MCP 响应
    cJSON* resp = cJSON_Parse(tool_result.c_str());
    if (!resp) return {1, "Failed to parse MCP response"};

    cJSON* resp_result = cJSON_GetObjectItem(resp, "result");
    cJSON* resp_error = cJSON_GetObjectItem(resp, "error");

    if (resp_error) {
        std::string err_msg = "MCP tool error";
        cJSON* msg = cJSON_GetObjectItem(resp_error, "message");
        if (msg && cJSON_IsString(msg)) err_msg += ": " + std::string(msg->valuestring);
        cJSON_Delete(resp);
        return {1, err_msg};
    }

    if (resp_result) {
        char* result_str = cJSON_PrintUnformatted(resp_result);
        std::string ret = result_str ? result_str : "{}";
        free(result_str);
        cJSON_Delete(resp);
        return {0, ret};
    }

    cJSON_Delete(resp);
    return {1, "No result in MCP response"};
}

void McpManager::SetCacheConfig(const finance::CacheConfig& config) {
    cache_config_ = config;
    // 保存到 NVS
    Settings settings(NVS_NAMESPACE, true);
    settings.SetInt("cache_tick_ttl", config.ticker_ttl_hours);
    settings.SetInt("cache_snap_ttl", config.snapshot_ttl_seconds);
}

finance::CacheConfig McpManager::GetCacheConfig() const {
    return cache_config_;
}

bool McpManager::ParseProxyToolName(const std::string& proxy_name, std::string* out_server_id, std::string* out_tool_name) {
    // 格式: finance_<server_id>_<tool_name>
    // server_id 可能包含连字符，如 a-share
    static const std::string prefix = "finance_";
    if (proxy_name.size() <= prefix.size() || proxy_name.substr(0, prefix.size()) != prefix) {
        return false;
    }
    std::string rest = proxy_name.substr(prefix.size());
    // 找到第一个下划线，前面是 server_id
    size_t pos = rest.find('_');
    if (pos == std::string::npos) return false;
    *out_server_id = rest.substr(0, pos);
    *out_tool_name = rest.substr(pos + 1);
    return true;
}

}  // namespace finance

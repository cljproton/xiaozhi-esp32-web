#include "mcp_manager.h"
#include "mcp_server.h"
#include "settings.h"
#include <esp_log.h>
#include <esp_random.h>
#include <algorithm>

namespace finance {

static const char* TAG = "FinanceMcpManager";
static const char* NVS_NAMESPACE = "finance_mcp";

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
        {"a-share", "A股行情", "https://fuyao.aicubes.cn/mcp/a-share", false, {}, false, "", ""},
        {"a-share-index", "指数与板块", "https://fuyao.aicubes.cn/mcp/a-share-index", false, {}, false, "", ""},
        {"meta", "标的元数据", "https://fuyao.aicubes.cn/mcp/meta", false, {}, false, "", ""},
        {"fund", "公募基金", "https://fuyao.aicubes.cn/mcp/fund", false, {}, false, "", ""},
        {"futures", "期货", "https://fuyao.aicubes.cn/mcp/futures", false, {}, false, "", ""},
        {"options", "期权", "https://fuyao.aicubes.cn/mcp/options", false, {}, false, "", ""},
        {"longbridge", "长桥(美港股)", "https://mcp.longbridge.cn", false, {"quote", "kline", "fundamental", "financial", "news"}, true, "", ""},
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
    api_key_ = settings.GetString("api_key", "");
    
    // Migrate old NVS keys (longer than 15 chars) to new short keys
    Settings settings_rw(NVS_NAMESPACE, true);
    bool migrated = false;
    
    for (auto& config : server_configs_) {
        // Read old keys if they exist, write to new keys
        std::string old_en = OldNvsKey(config.id, "enabled");
        std::string old_lb = OldNvsKey(config.id, "use_lb_auth");
        std::string old_ac = OldNvsKey(config.id, "lb_auth_code");
        std::string old_bt = OldNvsKey(config.id, "lb_bearer_token");
        std::string old_tl = OldNvsKey(config.id, "tools");
        
        std::string new_en = NvsKey(config.id, "en");
        std::string new_lb = NvsKey(config.id, "lb");
        std::string new_ac = NvsKey(config.id, "ac");
        std::string new_bt = NvsKey(config.id, "bt");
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
            
            // Migrate use_longbridge_auth
            val = settings.GetBool(old_lb, config.use_longbridge_auth);
            settings_rw.SetBool(new_lb, val);
            
            // Migrate lb_auth_code
            std::string str_val = settings.GetString(old_ac, "");
            settings_rw.SetString(new_ac, str_val);
            
            // Migrate lb_bearer_token
            str_val = settings.GetString(old_bt, "");
            settings_rw.SetString(new_bt, str_val);
            
            // Migrate tools
            str_val = settings.GetString(old_tl, "");
            settings_rw.SetString(new_tl, str_val);
            
            migrated = true;
            ESP_LOGI(TAG, "Migrated NVS keys for %s: old->new", config.id.c_str());
        }
    }
    
    if (migrated) {
        // Clear old keys
        for (const auto& config : server_configs_) {
            settings_rw.EraseKey(OldNvsKey(config.id, "enabled"));
            settings_rw.EraseKey(OldNvsKey(config.id, "use_lb_auth"));
            settings_rw.EraseKey(OldNvsKey(config.id, "lb_auth_code"));
            settings_rw.EraseKey(OldNvsKey(config.id, "lb_bearer_token"));
            settings_rw.EraseKey(OldNvsKey(config.id, "tools"));
        }
        ESP_LOGI(TAG, "NVS migration complete, old keys removed");
    }
    
    // Now load using new short keys
    for (auto& config : server_configs_) {
        config.enabled = settings.GetBool(NvsKey(config.id, "en"), config.enabled);
        config.use_longbridge_auth = settings.GetBool(NvsKey(config.id, "lb"), config.use_longbridge_auth);
        config.longbridge_auth_code = settings.GetString(NvsKey(config.id, "ac"), "");
        config.bearer_token = settings.GetString(NvsKey(config.id, "bt"), "");
        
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
}

void McpManager::SaveToNVS() {
    Settings settings(NVS_NAMESPACE, true);
    settings.SetString("api_key", api_key_);
    
    for (const auto& config : server_configs_) {
        settings.SetBool(NvsKey(config.id, "en"), config.enabled);
        settings.SetBool(NvsKey(config.id, "lb"), config.use_longbridge_auth);
        settings.SetString(NvsKey(config.id, "ac"), config.longbridge_auth_code);
        settings.SetString(NvsKey(config.id, "bt"), config.bearer_token);
        
        std::string allowed;
        for (size_t i = 0; i < config.allowed_tools.size(); ++i) {
            if (i > 0) allowed += ",";
            allowed += config.allowed_tools[i];
        }
        settings.SetString(NvsKey(config.id, "tl"), allowed);
    }
}

void McpManager::Initialize(const std::string& api_key) {
    if (!api_key.empty()) {
        api_key_ = api_key;
    }
    
    // Check if we can connect: either have api_key, or have longbridge server enabled
    bool can_connect = !api_key_.empty();
    if (!can_connect) {
        for (const auto& config : server_configs_) {
            if (config.enabled && config.use_longbridge_auth) {
                can_connect = true;
                break;
            }
        }
    }
    
    if (!can_connect) {
        ESP_LOGW(TAG, "No API key configured, MCP clients will not connect");
        return;
    }
    
    RefreshAll();
}

void McpManager::SetServerEnabled(const std::string& server_id, bool enabled) {
    for (auto& config : server_configs_) {
        if (config.id == server_id) {
            bool was_enabled = config.enabled;
            config.enabled = enabled;
            
            if (enabled && !was_enabled) {
                // For longbridge with OAuth, allow enabling without api_key
                if (api_key_.empty() && !config.use_longbridge_auth) {
                    ESP_LOGW(TAG, "Cannot enable %s: no API key", server_id.c_str());
                    config.enabled = false;
                    return;
                }
                RefreshAll();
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

void McpManager::AuthenticateLongbridge(const std::string& server_id, const std::string& auth_code, AuthCallback callback) {
    // Find the server config
    McpServerEntry* config = nullptr;
    for (auto& c : server_configs_) {
        if (c.id == server_id) {
            config = &c;
            break;
        }
    }
    
    if (!config) {
        callback(server_id, false, "Server not found");
        return;
    }
    
    if (!config->use_longbridge_auth) {
        callback(server_id, false, "Not a Longbridge server");
        return;
    }
    
    // Find the client matching server_id
    McpHttpClient* client = nullptr;
    for (auto& c : clients_) {
        if (c->GetServerId() == server_id && c->IsConnected()) {
            client = c.get();
            break;
        }
    }
    
    if (!client) {
        callback(server_id, false, "Longbridge client not connected");
        return;
    }
    
    // Store the auth code temporarily
    config->longbridge_auth_code = auth_code;
    SaveToNVS();
    
    // Call authenticate using a helper lambda
    auto auth_callback = [this, server_id, callback](const std::string& bearer_token, const std::string& error) {
        if (!error.empty()) {
            callback(server_id, false, error);
            return;
        }
        
        // Save bearer token
        for (auto& config : server_configs_) {
            if (config.id == server_id) {
                config.bearer_token = bearer_token;
                config.longbridge_auth_code.clear(); // Clear auth code after successful auth
                break;
            }
        }
        SaveToNVS();
        
        // Update the specific client with bearer token
        for (auto& c : clients_) {
            if (c->GetServerId() == server_id && c->IsConnected()) {
                // Re-register tools with the new bearer token
                for (const auto& config : server_configs_) {
                    if (config.id == server_id && config.enabled) {
                        RegisterProxyTools(c.get(), config);
                        break;
                    }
                }
                break;
            }
        }
        
        if (tools_changed_cb_) tools_changed_cb_();
        
        // Refresh all to recreate client with bearer token for main endpoint
        RefreshAll();
        
        callback(server_id, true, "");
    };
    
    client->AuthenticateWithCode(auth_code, auth_callback);
}  // end AuthenticateLongbridge

std::vector<McpServerEntry> McpManager::GetServerConfigs() const {
    return server_configs_;
}

void McpManager::RefreshAll() {
    // Check if we have at least one server that can connect (has api_key or is longbridge with bearer_token)
    bool can_connect = !api_key_.empty();
    if (!can_connect) {
        for (const auto& config : server_configs_) {
            if (config.enabled && config.use_longbridge_auth && !config.bearer_token.empty()) {
                can_connect = true;
                break;
            }
        }
    }
    if (!can_connect) {
        ESP_LOGW(TAG, "No API key or bearer token, skipping refresh");
        return;
    }
    
    for (const auto& config : server_configs_) {
        UnregisterProxyTools(config.id);
    }
    clients_.clear();
    
    for (const auto& config : server_configs_) {
        if (!config.enabled) continue;
        
        // For longbridge with use_longbridge_auth, always create client (agent endpoint needs no auth)
        // For other servers, require api_key or bearer_token
        std::string client_api_key = api_key_;
        if (config.use_longbridge_auth && !config.bearer_token.empty()) {
            client_api_key = config.bearer_token;
        } else if (config.bearer_token.empty()) {
            client_api_key = api_key_;
        }
        
        if (client_api_key.empty() && !config.use_longbridge_auth) {
            ESP_LOGW(TAG, "[%s] Skipping: no API key", config.id.c_str());
            continue;
        }
        
        // For longbridge without bearer_token yet, use empty api_key (agent endpoint is public)
        if (config.use_longbridge_auth && config.bearer_token.empty() && api_key_.empty()) {
            client_api_key = "";
        }
        
        finance::McpServerConfig client_config;
        client_config.name = config.id;
        client_config.url = config.url;
        client_config.api_key = client_api_key;
        client_config.enabled = true;
        client_config.use_longbridge_auth = config.use_longbridge_auth;
        
        auto client = std::make_unique<McpHttpClient>(client_config);
        auto* client_ptr = client.get();
        
        // If we have a bearer token, set it on the client
        if (!config.bearer_token.empty()) {
            client->SetBearerToken(config.bearer_token);
        }
        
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
    
    const auto& tools = client->GetTools();
    for (const auto& tool_def : tools) {
        if (!config.allowed_tools.empty()) {
            bool allowed = false;
            for (const auto& allowed_tool : config.allowed_tools) {
                if (allowed_tool == tool_def.name) {
                    allowed = true;
                    break;
                }
            }
            if (!allowed) continue;
        }
        
        std::string proxy_name = SanitizeToolName(config.id, tool_def.name);
        
        auto callback = [client, tool_name = tool_def.name, proxy_name](const PropertyList& args) -> ToolResult {
            std::string args_json = args.to_json();
            
            std::string result;
            std::string error;
            bool done = false;
            
            client->CallTool(tool_name, args_json, [&result, &error, &done](const std::string& r, const std::string& e) {
                result = r;
                error = e;
                done = true;
            });
            
            int timeout = 0;
            while (!done && timeout < 300) {
                vTaskDelay(pdMS_TO_TICKS(100));
                timeout++;
            }
            
            if (!done) {
                return std::unexpected("MCP tool call timeout");
            }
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
    ESP_LOGI(finance::TAG, "Tools for server %s should be hidden (restart recommended)", server_id.c_str());
}

}  // namespace finance

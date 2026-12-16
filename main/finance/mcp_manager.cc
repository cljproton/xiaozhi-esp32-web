#include "mcp_manager.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <algorithm>
#include "settings.h"

namespace finance {

static const char* TAG = "FinanceMcpManager";
static const char* NVS_NAMESPACE = "finance_mcp";

namespace {
// TLS 握手要 10KB 以上的栈；常驻任务栈放 PSRAM，内部 RAM 留给音频/WiFi
constexpr uint32_t kWorkerStack = 16384;
// 单次调用等待上限，与 mcp_client 的 10s 网络超时配套
constexpr int kCallTimeoutMs = 12000;
constexpr int kQueueDepth = 4;

// 把远端工具的 inputSchema 转成设备侧能声明的参数表。
// 福耀现有工具的参数只有 string/integer/number/boolean 四种，其它类型跳过。
PropertyList BuildProxyProperties(const std::string& schema_json) {
    PropertyList props;
    cJSON* schema = cJSON_Parse(schema_json.c_str());
    if (schema == nullptr) {
        return props;
    }

    cJSON* required = cJSON_GetObjectItem(schema, "required");
    cJSON* properties = cJSON_GetObjectItem(schema, "properties");
    if (!cJSON_IsObject(properties)) {
        cJSON_Delete(schema);
        return props;
    }

    cJSON* item = nullptr;
    cJSON_ArrayForEach (item, properties) {
        cJSON* type = cJSON_GetObjectItem(item, "type");
        if (item->string == nullptr || !cJSON_IsString(type)) {
            continue;
        }
        std::string name = item->string;
        std::string type_str = type->valuestring;
        cJSON* def = cJSON_GetObjectItem(item, "default");

        Property property(name, kPropertyTypeString);
        if (type_str == "string") {
            property = cJSON_IsString(def)
                           ? Property(name, kPropertyTypeString, std::string(def->valuestring))
                           : Property(name, kPropertyTypeString);
        } else if (type_str == "integer" || type_str == "number") {
            property = cJSON_IsNumber(def)
                           ? Property(name, kPropertyTypeInteger, (int)def->valuedouble)
                           : Property(name, kPropertyTypeInteger);
        } else if (type_str == "boolean") {
            property = cJSON_IsBool(def)
                           ? Property(name, kPropertyTypeBoolean, (bool)cJSON_IsTrue(def))
                           : Property(name, kPropertyTypeBoolean);
        } else {
            ESP_LOGW(TAG, "Skip parameter %s of unsupported type %s", name.c_str(),
                     type_str.c_str());
            continue;
        }

        // Property 没有 enum 字段，把可选值写进描述里
        std::string desc;
        cJSON* desc_item = cJSON_GetObjectItem(item, "description");
        if (cJSON_IsString(desc_item) && desc_item->valuestring != nullptr) {
            desc = desc_item->valuestring;
        }
        cJSON* enum_item = cJSON_GetObjectItem(item, "enum");
        if (cJSON_IsArray(enum_item)) {
            std::string values;
            cJSON* value = nullptr;
            cJSON_ArrayForEach (value, enum_item) {
                if (!cJSON_IsString(value)) {
                    continue;
                }
                if (!values.empty()) {
                    values += "/";
                }
                values += value->valuestring;
            }
            if (!values.empty()) {
                desc += "（可选值：" + values + "）";
            }
        }
        if (desc.size() > 160) {
            desc.resize(160);
        }
        if (!desc.empty()) {
            property.SetDescription(desc);
        }

        bool is_required = false;
        cJSON* req = nullptr;
        cJSON_ArrayForEach (req, required) {
            if (cJSON_IsString(req) && name == req->valuestring) {
                is_required = true;
                break;
            }
        }
        if (!is_required && !property.has_default_value()) {
            property.SetOptional();
        }
        props.AddProperty(property);
    }

    cJSON_Delete(schema);
    return props;
}
}  // namespace

// worker 执行的一项任务：调用工具，或整体重连
struct McpManager::CallJob {
    enum class Kind { kRefresh, kCall };

    Kind kind = Kind::kCall;
    std::shared_ptr<McpHttpClient> client;
    std::string tool;
    std::string args;
    std::string result;
    std::string error;

    bool reconnect_all = false;

    // 由 job_mutex_ 保护
    bool finished = false;
    bool abandoned = false;
};

McpManager::McpManager(McpServer& mcp_server) : mcp_server_(mcp_server) {
    LoadDefaultConfigs();
    StartWorker();
}

McpManager::~McpManager() {
    std::vector<McpServerEntry> configs;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        configs = server_configs_;
    }
    for (const auto& config : configs) {
        UnregisterProxyTools(config.id);
    }
}

void McpManager::StartWorker() {
    call_queue_ = xQueueCreate(kQueueDepth, sizeof(CallJob*));
    job_mutex_ = xSemaphoreCreateMutex();
    if (call_queue_ == nullptr || job_mutex_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create MCP worker primitives");
        return;
    }
    // 常驻任务：优先级低于音频解码（6），固定 core 0（网络核）
    BaseType_t created =
        xTaskCreatePinnedToCoreWithCaps(WorkerTask, "mcp_worker", kWorkerStack, this, 4, &worker_,
                                        0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        ESP_LOGW(TAG, "PSRAM stack unavailable, falling back to internal RAM");
        created =
            xTaskCreatePinnedToCore(WorkerTask, "mcp_worker", kWorkerStack, this, 4, &worker_, 0);
    }
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create MCP worker task");
        worker_ = nullptr;
    }
}

void McpManager::WorkerTask(void* arg) {
    auto* self = static_cast<McpManager*>(arg);
    while (true) {
        CallJob* job = nullptr;
        if (xQueueReceive(self->call_queue_, &job, portMAX_DELAY) != pdTRUE || job == nullptr) {
            break;
        }

        if (job->kind == CallJob::Kind::kRefresh) {
            self->refresh_pending_ = false;
            bool reconnect_all = self->refresh_reconnect_all_.exchange(false) || job->reconnect_all;
            delete job;
            self->RefreshAll(reconnect_all);
            self->refresh_done_ = true;
            continue;
        } else if (job->client) {
            // CallTool 内部同步完成，结果直接写回 job
            job->client->CallTool(job->tool, job->args,
                                  [job](const std::string& result, const std::string& error) {
                                      job->result = result;
                                      job->error = error;
                                  });
        }

        // 交接：谁最后看到 finished/abandoned，谁负责释放
        xSemaphoreTake(self->job_mutex_, portMAX_DELAY);
        job->finished = true;
        bool release = job->abandoned;
        xSemaphoreGive(self->job_mutex_);
        if (release) {
            delete job;
        }
    }
    vTaskDelete(nullptr);
}

bool McpManager::CallOnWorker(const std::shared_ptr<McpHttpClient>& client, const std::string& tool,
                              const std::string& args, std::string* out_result,
                              std::string* out_error) {
    if (!client) {
        *out_error = "server not connected";
        return false;
    }
    if (call_queue_ == nullptr || job_mutex_ == nullptr) {
        *out_error = "MCP worker unavailable";
        return false;
    }

    auto* job = new CallJob();
    job->kind = CallJob::Kind::kCall;
    job->client = client;
    job->tool = tool;
    job->args = args;

    if (xQueueSend(call_queue_, &job, pdMS_TO_TICKS(2000)) != pdTRUE) {
        delete job;
        *out_error = "MCP busy, try again later";
        return false;
    }

    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(kCallTimeoutMs);
    bool finished = false;
    while (xTaskGetTickCount() < deadline) {
        xSemaphoreTake(job_mutex_, portMAX_DELAY);
        finished = job->finished;
        xSemaphoreGive(job_mutex_);
        if (finished)
            break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    xSemaphoreTake(job_mutex_, portMAX_DELAY);
    finished = job->finished;
    // 超时且 worker 还没完成：交给 worker 释放，避免和进行中的请求抢这块内存
    if (!finished)
        job->abandoned = true;
    xSemaphoreGive(job_mutex_);

    if (!finished) {
        *out_error = "MCP call timeout";
        return false;
    }

    *out_result = job->result;
    *out_error = job->error;
    delete job;
    return true;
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
        if (nvs_get_str(settings_rw.GetHandle(), old_en.c_str(), nullptr, &len) == ESP_OK &&
            len > 0) {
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
                std::string tool = allowed.substr(
                    start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!tool.empty())
                    config.allowed_tools.push_back(tool);
                if (comma == std::string::npos)
                    break;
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

    std::vector<McpServerEntry> configs;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        configs = server_configs_;
    }

    for (const auto& config : configs) {
        settings.SetBool(NvsKey(config.id, "en"), config.enabled);

        std::string allowed;
        for (size_t i = 0; i < config.allowed_tools.size(); ++i) {
            if (i > 0)
                allowed += ",";
            allowed += config.allowed_tools[i];
        }
        settings.SetString(NvsKey(config.id, "tl"), allowed);
    }

    // 缓存配置
    settings.SetInt("cache_tick_ttl", cache_config_.ticker_ttl_hours);
    settings.SetInt("cache_snap_ttl", cache_config_.snapshot_ttl_seconds);
}

void McpManager::SetApiKey(const std::string& api_key) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    api_key_ = api_key;
}

void McpManager::Initialize(const std::string& api_key) {
    if (!api_key.empty()) {
        SetApiKey(api_key);
    }

    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        if (api_key_.empty()) {
            ESP_LOGW(TAG, "No API key configured, MCP clients will not connect");
            return;
        }
    }

    // 换了 API Key，所有旧连接都失效
    StartRefresh(true);
}

void McpManager::SetServerEnabled(const std::string& server_id, bool enabled) {
    enum class Action { kNone, kUnregister, kRefresh } action = Action::kNone;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        for (auto& config : server_configs_) {
            if (config.id != server_id)
                continue;
            found = true;
            if (config.enabled == enabled)
                break;
            config.enabled = enabled;
            if (!enabled) {
                action = Action::kUnregister;
            } else if (api_key_.empty()) {
                ESP_LOGW(TAG, "Cannot enable %s: no API key", server_id.c_str());
                config.enabled = false;
            } else {
                action = Action::kRefresh;
            }
            break;
        }
    }
    if (!found)
        return;

    if (action == Action::kUnregister) {
        UnregisterProxyTools(server_id);
    }
    SaveToNVS();
    if (action == Action::kRefresh) {
        StartRefresh();
    }
}

void McpManager::SetAllowedTools(const std::string& server_id,
                                 const std::vector<std::string>& tools) {
    McpServerEntry entry;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        for (auto& config : server_configs_) {
            if (config.id != server_id)
                continue;
            config.allowed_tools = tools;
            entry = config;
            found = true;
            break;
        }
    }
    if (!found)
        return;

    SaveToNVS();

    // 旧客户端只留了旧白名单的参数表，新勾选的工具没有 schema。
    // 丢掉它让刷新重新拉一次 tools/list，顺便把旧工具摘掉。
    UnregisterProxyTools(server_id);
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        clients_.erase(std::remove_if(clients_.begin(), clients_.end(),
                                      [&](const auto& c) { return c->GetServerId() == server_id; }),
                       clients_.end());
    }
    if (entry.enabled) {
        StartRefresh();
    }
}

std::vector<McpServerEntry> McpManager::GetServerConfigs() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return server_configs_;
}

void McpManager::StartRefresh(bool reconnect_all) {
    if (call_queue_ == nullptr) {
        ESP_LOGE(TAG, "MCP worker unavailable, refresh skipped");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        if (api_key_.empty()) {
            ESP_LOGW(TAG, "No API key configured, skipping refresh");
            return;
        }
    }

    if (reconnect_all) {
        refresh_reconnect_all_ = true;
    }
    // 已经有一次刷新在排队/执行，改配置的人只需要最后的状态
    if (refresh_pending_.exchange(true)) {
        return;
    }

    refresh_done_ = false;
    auto* job = new CallJob();
    job->kind = CallJob::Kind::kRefresh;
    job->reconnect_all = reconnect_all;
    if (xQueueSend(call_queue_, &job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "Refresh queue full, dropped");
        delete job;
        // 别让 pending 卡住，否则之后所有刷新都被当成重复请求丢掉
        refresh_pending_ = false;
        refresh_done_ = true;
    }
}

bool McpManager::WaitForRefresh(int timeout_ms) {
    int waited = 0;
    while (!refresh_done_.load() && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited += 20;
    }
    return refresh_done_.load();
}

void McpManager::RefreshAll(bool reconnect_all) {
    std::string api_key;
    std::vector<McpServerEntry> configs;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        api_key = api_key_;
        configs = server_configs_;
    }
    if (api_key.empty()) {
        ESP_LOGW(TAG, "No API key configured, skipping refresh");
        return;
    }

    // 已经连上的客户端保留，除非换了 API Key 要全部重连
    std::vector<std::shared_ptr<McpHttpClient>> existing;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        existing.swap(clients_);
    }
    for (const auto& config : configs) {
        UnregisterProxyTools(config.id);
    }

    for (const auto& config : configs) {
        if (!config.enabled)
            continue;

        std::shared_ptr<McpHttpClient> reuse;
        if (!reconnect_all) {
            for (const auto& c : existing) {
                if (c->GetServerId() == config.id && c->IsConnected()) {
                    reuse = c;
                    break;
                }
            }
        }
        if (reuse) {
            RegisterProxyTools(reuse, config);
            std::lock_guard<std::mutex> lock(clients_mutex_);
            clients_.push_back(reuse);
            ESP_LOGI(TAG, "[%s] reused existing connection", config.id.c_str());
            continue;
        }

        McpServerConfig client_config;
        client_config.name = config.id;
        client_config.url = config.url;
        client_config.api_key = api_key;
        client_config.enabled = true;

        ESP_LOGI(TAG, "[%s] connecting: internal free %u KB (largest %u KB), PSRAM free %u KB",
                 config.id.c_str(), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

        auto client = std::make_shared<McpHttpClient>(client_config);
        client->SetAllowedTools(config.allowed_tools);
        // TLS 握手要临时申请内部 DMA 缓冲，WiFi 扫描/漫游时可能失败一次；
        // 隔 2 秒重试一次，避免服务一直停在未连接状态。
        bool connected = false;
        std::string error;
        for (int attempt = 0; attempt < 2 && !connected; ++attempt) {
            if (attempt > 0) {
                ESP_LOGW(TAG, "[%s] retrying connection in 2s", config.id.c_str());
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
            error.clear();
            // ListTools 同步跑完，之后这个客户端的状态不再变化（只读），
            // 所以可以放心地再发布到 clients_，其它任务读取时不会撞上写。
            client->ListTools([&](const std::vector<McpToolDef>&, const std::string& err) {
                connected = err.empty();
                error = err;
            });
        }
        if (connected) {
            RegisterProxyTools(client, config);
            if (tools_changed_cb_)
                tools_changed_cb_();
        } else {
            ESP_LOGE(TAG, "[%s] Failed to list tools: %s", config.id.c_str(), error.c_str());
        }
        if (status_cb_)
            status_cb_(config.id, connected, connected ? "" : error);

        std::lock_guard<std::mutex> lock(clients_mutex_);
        clients_.push_back(client);
    }
}

std::string McpManager::SanitizeToolName(const std::string& server_id,
                                         const std::string& tool_name) {
    return "finance_" + server_id + "_" + tool_name;
}

void McpManager::RegisterProxyTools(const std::shared_ptr<McpHttpClient>& client,
                                    const McpServerEntry& config) {
    if (!client || !client->IsConnected())
        return;

    // 只注册白名单里的工具：云端 MCP 只接受 32 个工具，把上百个代理工具全塞进去
    // 会被截断并在设备上弹“工具数量已达上限”。空白名单 = 一个都不注册。
    if (config.allowed_tools.empty()) {
        ESP_LOGI(TAG, "[%s] no whitelisted tools, nothing registered", config.id.c_str());
        return;
    }

    std::lock_guard<std::mutex> lock(tools_mutex_);

    const auto& tools = client->GetTools();
    for (const auto& tool_def : tools) {
        bool allowed = false;
        for (const auto& allowed_tool : config.allowed_tools) {
            if (allowed_tool == tool_def.name) {
                allowed = true;
                break;
            }
        }
        if (!allowed)
            continue;

        // 捕获 shared_ptr：即使服务被禁用/重连，进行中的调用也不会踩到已释放的客户端
        auto callback = [this, client,
                         tool_name = tool_def.name](const PropertyList& args) -> ToolResult {
            std::string result;
            std::string error;
            // 调用方可能是 MQTT/httpd 任务，栈不够 TLS 握手
            CallOnWorker(client, tool_name, args.arguments_json(), &result, &error);
            if (!error.empty()) {
                return std::unexpected("MCP error: " + error);
            }

            cJSON* resp = cJSON_Parse(result.c_str());
            if (!resp)
                return std::unexpected("Failed to parse MCP response");

            cJSON* resp_result = cJSON_GetObjectItem(resp, "result");
            cJSON* resp_error = cJSON_GetObjectItem(resp, "error");

            if (resp_error) {
                std::string err_msg = "MCP tool error";
                cJSON* msg = cJSON_GetObjectItem(resp_error, "message");
                if (msg && cJSON_IsString(msg))
                    err_msg += ": " + std::string(msg->valuestring);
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

        PropertyList props = BuildProxyProperties(tool_def.input_schema);
        mcp_server_.AddTool(SanitizeToolName(config.id, tool_def.name), tool_def.description, props,
                            callback);
        ESP_LOGD(TAG, "Registered proxy tool: %s", tool_def.name.c_str());
    }
}

void McpManager::UnregisterProxyTools(const std::string& server_id) {
    // 代理工具的回调捕获了客户端，先摘掉工具再销毁客户端
    std::lock_guard<std::mutex> lock(tools_mutex_);
    mcp_server_.RemoveToolsWithPrefix("finance_" + server_id + "_");
}

std::vector<std::string> McpManager::GetServerTools(const std::string& server_id) const {
    std::shared_ptr<McpHttpClient> client;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        for (const auto& c : clients_) {
            if (c->GetServerId() == server_id) {
                client = c;
                break;
            }
        }
    }
    if (!client || !client->IsConnected())
        return {};

    const auto& tools = client->GetTools();
    std::vector<std::string> names;
    names.reserve(tools.size());
    for (const auto& t : tools)
        names.push_back(t.name);
    return names;
}

finance::ServerStatus McpManager::GetServerStatus(const std::string& server_id) const {
    finance::ServerStatus status;
    {
        std::shared_ptr<McpHttpClient> client;
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (const auto& c : clients_) {
                if (c->GetServerId() == server_id) {
                    client = c;
                    break;
                }
            }
        }
        if (client) {
            status.connected = client->IsConnected();
            status.error = client->GetLastError();
            if (status.connected) {
                const auto& tools = client->GetTools();
                status.tools.reserve(tools.size());
                for (const auto& t : tools)
                    status.tools.push_back(t.name);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        for (const auto& config : server_configs_) {
            if (config.id == server_id) {
                status.enabled_tools = config.allowed_tools;
                break;
            }
        }
    }
    return status;
}

finance::ToolTestResult McpManager::TestTool(const std::string& tool_name,
                                             const std::string& arguments_json) {
    finance::ToolTestResult result;
    // 查找对应的 client
    std::string server_id, actual_tool;
    if (!ParseProxyToolName(tool_name, &server_id, &actual_tool)) {
        return {1, "Invalid tool name format: " + tool_name};
    }

    std::shared_ptr<McpHttpClient> target_client;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        for (const auto& client : clients_) {
            if (client->GetServerId() == server_id && client->IsConnected()) {
                target_client = client;
                break;
            }
        }
    }
    if (!target_client) {
        return {1, "Server not connected: " + server_id};
    }

    std::string tool_result, error;
    CallOnWorker(target_client, actual_tool, arguments_json, &tool_result, &error);
    if (!error.empty()) {
        return {1, "MCP error: " + error};
    }

    // 解析 MCP 响应
    cJSON* resp = cJSON_Parse(tool_result.c_str());
    if (!resp)
        return {1, "Failed to parse MCP response"};

    cJSON* resp_result = cJSON_GetObjectItem(resp, "result");
    cJSON* resp_error = cJSON_GetObjectItem(resp, "error");

    if (resp_error) {
        std::string err_msg = "MCP tool error";
        cJSON* msg = cJSON_GetObjectItem(resp_error, "message");
        if (msg && cJSON_IsString(msg))
            err_msg += ": " + std::string(msg->valuestring);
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

finance::CacheConfig McpManager::GetCacheConfig() const { return cache_config_; }

bool McpManager::ParseProxyToolName(const std::string& proxy_name, std::string* out_server_id,
                                    std::string* out_tool_name) {
    // 格式: finance_<server_id>_<tool_name>
    // server_id 可能包含连字符，如 a-share
    static const std::string prefix = "finance_";
    if (proxy_name.size() <= prefix.size() || proxy_name.substr(0, prefix.size()) != prefix) {
        return false;
    }
    std::string rest = proxy_name.substr(prefix.size());
    // 找到第一个下划线，前面是 server_id
    size_t pos = rest.find('_');
    if (pos == std::string::npos)
        return false;
    *out_server_id = rest.substr(0, pos);
    *out_tool_name = rest.substr(pos + 1);
    return true;
}

}  // namespace finance

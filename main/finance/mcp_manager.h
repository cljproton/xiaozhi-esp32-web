#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "mcp_client.h"
#include "mcp_server.h"

namespace finance {

// 单个 MCP 服务器的配置（存储在 NVS）
struct McpServerEntry {
    std::string id;        // 唯一标识: a-share, a-share-index, meta, fund, futures, options
    std::string name;      // 显示名称
    std::string url;       // MCP endpoint URL
    bool enabled = false;  // 是否启用
    std::vector<std::string> allowed_tools;  // 允许的工具名（空=全部）
};

// 服务器连接状态
struct ServerStatus {
    bool connected = false;
    std::string error;
    std::vector<std::string> tools;
    std::vector<std::string> enabled_tools;
};

// 工具测试结果
struct ToolTestResult {
    int code;             // 0=成功, 非0=失败
    std::string message;  // 成功时为工具返回结果(JSON字符串)，失败时为错误信息
};

// 缓存配置
struct CacheConfig {
    int ticker_ttl_hours = 12;
    int snapshot_ttl_seconds = 30;
};

// MCP 管理器：管理多个 MCP 连接，代理工具注册到本地 McpServer
class McpManager {
public:
    using StatusCallback =
        std::function<void(const std::string& server_id, bool connected, const std::string& error)>;
    using ToolsChangedCallback = std::function<void()>;

    explicit McpManager(McpServer& mcp_server);
    ~McpManager();

    // 初始化：换 API Key 并触发重连（入队，立即返回）
    void Initialize(const std::string& api_key);

    // 只记录 API Key，不发起连接。联网前（tcpip 未就绪）只能用这个。
    void SetApiKey(const std::string& api_key);

    // 启用/禁用某个 MCP 服务
    void SetServerEnabled(const std::string& server_id, bool enabled);

    // 设置允许的工具白名单
    void SetAllowedTools(const std::string& server_id, const std::vector<std::string>& tools);

    // 获取所有服务器状态
    std::vector<McpServerEntry> GetServerConfigs() const;

    // 获取指定服务器的工具列表
    std::vector<std::string> GetServerTools(const std::string& server_id) const;

    // 获取指定服务器的连接状态
    ServerStatus GetServerStatus(const std::string& server_id) const;

    // 测试工具调用（同步等待结果，有超时上限）
    ToolTestResult TestTool(const std::string& tool_name, const std::string& arguments_json);

    // 后台重连服务（入队到常驻 worker，立即返回）。
    // reconnect_all=false 时保留已连上的连接，只补连没连上的。
    void StartRefresh(bool reconnect_all = false);

    // 等这次刷新跑完（调用方用于把代理工具赶在网关拉目录之前注册好）
    bool WaitForRefresh(int timeout_ms);

    // 设置回调
    void SetStatusCallback(StatusCallback cb) { status_cb_ = std::move(cb); }
    void SetToolsChangedCallback(ToolsChangedCallback cb) { tools_changed_cb_ = std::move(cb); }

    // 获取 API Key
    const std::string& GetApiKey() const { return api_key_; }

    // 缓存配置
    void SetCacheConfig(const CacheConfig& config);
    CacheConfig GetCacheConfig() const;

private:
    struct CallJob;

    McpServer& mcp_server_;
    std::string api_key_;
    std::vector<std::shared_ptr<McpHttpClient>> clients_;
    std::vector<McpServerEntry> server_configs_;

    StatusCallback status_cb_;
    ToolsChangedCallback tools_changed_cb_;

    // 缓存配置
    CacheConfig cache_config_;

    // httpd / MQTT / worker 三个任务会同时碰这些容器，各自短锁保护
    mutable std::mutex config_mutex_;
    mutable std::mutex clients_mutex_;
    mutable std::mutex tools_mutex_;

    // 连续点击只跑一次刷新：排队等待的刷新没有意义
    std::atomic<bool> refresh_pending_{false};
    std::atomic<bool> refresh_reconnect_all_{false};
    std::atomic<bool> refresh_done_{true};

    QueueHandle_t call_queue_ = nullptr;
    SemaphoreHandle_t job_mutex_ = nullptr;
    TaskHandle_t worker_ = nullptr;

    void StartWorker();
    static void WorkerTask(void* arg);
    void RefreshAll(bool reconnect_all);
    // 把一次工具调用交给 worker 执行，调用方最多等 kCallTimeoutMs
    bool CallOnWorker(const std::shared_ptr<McpHttpClient>& client, const std::string& tool,
                      const std::string& args, std::string* out_result, std::string* out_error);

    void LoadDefaultConfigs();
    void LoadFromNVS();
    void SaveToNVS();
    void RegisterProxyTools(const std::shared_ptr<McpHttpClient>& client,
                            const McpServerEntry& config);
    void UnregisterProxyTools(const std::string& server_id);
    static std::string SanitizeToolName(const std::string& server_id, const std::string& tool_name);
    // 解析代理工具名中的 server_id: finance_<server_id>_<tool>
    static bool ParseProxyToolName(const std::string& proxy_name, std::string* out_server_id,
                                   std::string* out_tool_name);
};

}  // namespace finance

#pragma once

#include "mcp_client.h"
#include "mcp_server.h"
#include <vector>
#include <memory>
#include <string>
#include <functional>

namespace finance {

// 单个 MCP 服务器的配置（存储在 NVS）
struct McpServerEntry {
    std::string id;           // 唯一标识: a-share, a-share-index, meta, fund, futures, options
    std::string name;         // 显示名称
    std::string url;          // MCP endpoint URL
    bool enabled = false;     // 是否启用
    std::vector<std::string> allowed_tools;  // 允许的工具名（空=全部）
    // Longbridge auth code flow
    bool use_longbridge_auth = false;
    std::string longbridge_auth_code;  // 临时存储，认证后清除
    std::string bearer_token;  // 认证后的 Bearer token
};

// MCP 管理器：管理多个 MCP 连接，代理工具注册到本地 McpServer
class McpManager {
public:
    using StatusCallback = std::function<void(const std::string& server_id, bool connected, const std::string& error)>;
    using ToolsChangedCallback = std::function<void()>;
    using AuthCallback = std::function<void(const std::string& server_id, bool success, const std::string& error)>;

    explicit McpManager(McpServer& mcp_server);
    ~McpManager();

    // 初始化：加载配置，创建客户端
    void Initialize(const std::string& api_key);

    // 启用/禁用某个 MCP 服务
    void SetServerEnabled(const std::string& server_id, bool enabled);

    // 设置允许的工具白名单
    void SetAllowedTools(const std::string& server_id, const std::vector<std::string>& tools);

    // 获取所有服务器状态
    std::vector<McpServerEntry> GetServerConfigs() const;

    // 刷新所有连接
    void RefreshAll();

    // 长桥授权码认证
    void AuthenticateLongbridge(const std::string& server_id, const std::string& auth_code, AuthCallback callback);

    // 设置回调
    void SetStatusCallback(StatusCallback cb) { status_cb_ = std::move(cb); }
    void SetToolsChangedCallback(ToolsChangedCallback cb) { tools_changed_cb_ = std::move(cb); }

    // 获取 API Key
    const std::string& GetApiKey() const { return api_key_; }

private:
    McpServer& mcp_server_;
    std::string api_key_;
    std::vector<std::unique_ptr<McpHttpClient>> clients_;
    std::vector<McpServerEntry> server_configs_;
    
    StatusCallback status_cb_;
    ToolsChangedCallback tools_changed_cb_;

    void LoadDefaultConfigs();
    void LoadFromNVS();
    void SaveToNVS();
    void RegisterProxyTools(McpHttpClient* client, const McpServerEntry& config);
    void UnregisterProxyTools(const std::string& server_id);
    static std::string SanitizeToolName(const std::string& server_id, const std::string& tool_name);
};

}  // namespace finance

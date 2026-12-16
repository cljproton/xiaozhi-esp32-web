#pragma once

#include <functional>
#include <string>
#include <vector>

namespace finance {

struct McpToolDef {
    std::string name;
    std::string description;
    // 远端 inputSchema 原文，只保留白名单里的工具（给 AI 看参数）
    std::string input_schema;
};

struct McpServerConfig {
    std::string name;
    std::string url;
    std::string api_key;
    bool enabled = true;
};

class McpHttpClient {
public:
    using ToolListCallback =
        std::function<void(const std::vector<McpToolDef>&, const std::string& error)>;
    using ToolCallCallback =
        std::function<void(const std::string& result_json, const std::string& error)>;

    explicit McpHttpClient(const McpServerConfig& config);
    ~McpHttpClient();

    void ListTools(ToolListCallback callback);
    void CallTool(const std::string& tool_name, const std::string& arguments_json,
                  ToolCallCallback callback);

    bool IsConnected() const { return connected_; }
    const std::string& GetLastError() const { return last_error_; }
    const std::vector<McpToolDef>& GetTools() const { return tools_; }
    const std::string& GetServerId() const { return config_.name; }
    // 只给白名单工具保留 inputSchema，别让几十个用不上的 schema 常驻内存
    void SetAllowedTools(const std::vector<std::string>& tools) { allowed_tools_ = tools; }

private:
    bool ParseToolsList(const std::string& json);

    McpServerConfig config_;
    std::vector<McpToolDef> tools_;
    std::vector<std::string> allowed_tools_;
    bool connected_ = false;
    std::string last_error_;
    std::string main_url_;
};

}  // namespace finance

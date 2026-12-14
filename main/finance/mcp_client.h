#pragma once

#include <string>
#include <vector>
#include <functional>

namespace finance {

struct McpToolDef {
    std::string name;
    std::string description;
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
    using ToolListCallback = std::function<void(const std::vector<McpToolDef>&, const std::string& error)>;
    using ToolCallCallback = std::function<void(const std::string& result_json, const std::string& error)>;

    explicit McpHttpClient(const McpServerConfig& config);
    ~McpHttpClient();

    void ListTools(ToolListCallback callback);
    void CallTool(const std::string& tool_name, const std::string& arguments_json, ToolCallCallback callback);

    bool IsConnected() const { return connected_; }
    const std::string& GetLastError() const { return last_error_; }
    const std::vector<McpToolDef>& GetTools() const { return tools_; }
    const std::string& GetServerId() const { return config_.name; }

private:
    void DoRequest(const std::string& url, const std::string& body, const std::string& auth_header,
                   std::function<void(const std::string&, const std::string&)> callback);
    std::string ExtractJsonFromSSE(const std::string& sse_response);
    void ParseToolsList(const std::string& json);

    McpServerConfig config_;
    std::vector<McpToolDef> tools_;
    bool connected_ = false;
    std::string last_error_;
    std::string session_id_;
    std::string main_url_;
};

}  // namespace finance

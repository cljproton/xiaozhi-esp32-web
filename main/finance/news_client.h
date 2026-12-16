#pragma once

#include <string>
#include <vector>
#include <functional>
#include <cstdint>

namespace finance {

struct NewsItem {
    std::string title;
    std::string summary;
    int64_t publish_time = 0;  // Unix 秒
    std::string url;
    std::string symbol;        // 命中的自选股代码
};

class FinanceNewsClient {
public:
    explicit FinanceNewsClient(const std::string& api_key = "") : api_key_(api_key) {}
    ~FinanceNewsClient();
    
    void SetApiKey(const std::string& key) { api_key_ = key; }

    // 按自选股代码批量搜索新闻
    // symbols: 如 {"SH.600519", "HK.00700", "US.AAPL"}
    // cb: 回调返回合并去重后的新闻列表（按时间倒序）
    void FetchWatchlistNews(const std::vector<std::string>& symbols,
                            std::function<void(const std::vector<NewsItem>&, const std::string& error)> cb);

    // 同步阻塞版本（用于测试/调试）
    bool FetchWatchlistNewsSync(const std::vector<std::string>& symbols,
                                std::vector<NewsItem>* out_items,
                                std::string* out_error);

    void SetMaxCache(size_t n) { max_cache_ = n; }
    void SetNewsType(int type) { news_type_ = type; }  // 1新闻 2公告 3研报
    void SetSize(int size) { size_ = size; }

    const std::vector<NewsItem>& GetCachedNews() const { return cache_; }

private:
    bool FetchSingle(const std::string& symbol, std::vector<NewsItem>* out_items, std::string* out_error);
    void MergeAndDedup(std::vector<NewsItem>* items);
    static std::string UrlEncode(const std::string& str);
    static uint32_t SimpleHash(const std::string& str);

    std::string api_key_;
    size_t max_cache_ = 30;
    int news_type_ = 1;
    int size_ = 10;
    std::vector<NewsItem> cache_;
};

}  // namespace finance
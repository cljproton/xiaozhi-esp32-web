#pragma once

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "news_client.h"

namespace finance {

struct WatchItem {
    std::string thscode;        // 如 "SH.600519" / "HK.00700" / "US.AAPL"
    std::string name;           // 显示名
    float alert_up_pct = 0;     // 涨幅触发阈值 %
    float alert_down_pct = 0;   // 跌幅触发阈值 %
    float alert_up_price = 0;   // 价格上限触发
    float alert_down_price = 0; // 价格下限触发
    bool enabled = true;
    uint32_t added_at = 0;
};

// 使用 news_client.h 中的 NewsItem
using NewsItem = finance::NewsItem;

class DeviceFinance {
public:
    DeviceFinance() = default;
    ~DeviceFinance();

    void Start();
    void Stop();

    // 自选股管理
    void AddWatch(const WatchItem& item);
    void RemoveWatch(const std::string& thscode);
    void UpdateWatch(const std::string& thscode, const WatchItem& item);
    std::vector<WatchItem> GetWatchList() const;
    bool LoadFromNVS();
    void SaveToNVS();

    // 价格轮询设置
    void SetPollIntervalSec(int sec) { poll_interval_sec_ = std::max(10, sec); }
    int GetPollIntervalSec() const { return poll_interval_sec_; }

    // 新闻轮询设置
    void SetNewsIntervalSec(int sec) { news_interval_sec_ = std::max(60, sec); }
    int GetNewsIntervalSec() const { return news_interval_sec_; }
    void SetNewsType(int type) { news_type_ = type; }
    int GetNewsType() const { return news_type_; }

    // 启用/禁用
    void SetPriceAlertEnabled(bool en) { price_alert_enabled_ = en; }
    void SetNewsEnabled(bool en) { news_enabled_ = en; }
    bool IsPriceAlertEnabled() const { return price_alert_enabled_; }
    bool IsNewsEnabled() const { return news_enabled_; }

    // 回调：TTS 播报
    using SpeakCallback = std::function<void(const std::string& text)>;
    void SetSpeakCallback(SpeakCallback cb) { speak_cb_ = std::move(cb); }

    // 回调：获取快照
    using SnapshotCallback = std::function<bool(const std::vector<std::string>& symbols,
                                                std::vector<std::string>* out_json,
                                                std::string* out_error)>;
    void SetSnapshotCallback(SnapshotCallback cb) { snapshot_cb_ = std::move(cb); }

    // 回调：获取新闻
    using NewsCallback = std::function<void(const std::vector<std::string>& symbols,
                                            std::function<void(const std::vector<NewsItem>&, const std::string&)>)>;
    void SetNewsCallback(NewsCallback cb) { news_cb_ = std::move(cb); }

    // 触发一次立即拉取新闻（供 Web 测试用）
    void TriggerNewsFetch() { OnNewsTimer(); }

    // 获取缓存的新闻
    const std::vector<NewsItem>& GetNewsCache() const { return news_cache_; }

private:
    static void PriceTimerCallback(TimerHandle_t timer);
    void OnPriceTimer();

    static void NewsTimerCallback(TimerHandle_t timer);
    void OnNewsTimer();

    void CheckAlerts(const std::vector<std::string>& symbols,
                     const std::vector<std::string>& snapshots_json);

    void SpeakNewsItems(const std::vector<NewsItem>& items);

    static constexpr const char* kNvsPrefix = "fin_watch_";
    static constexpr int kMaxWatch = 30;
    static constexpr uint32_t kDebounceMs = 5 * 60 * 1000;  // 5 分钟去抖

    std::vector<WatchItem> watch_list_;
    mutable std::recursive_mutex watch_mutex_;

    TimerHandle_t price_timer_ = nullptr;
    TimerHandle_t news_timer_ = nullptr;

    int poll_interval_sec_ = 60;
    int news_interval_sec_ = 1800;
    int news_type_ = 1;

    bool price_alert_enabled_ = true;
    bool news_enabled_ = true;

    SpeakCallback speak_cb_;
    SnapshotCallback snapshot_cb_;
    NewsCallback news_cb_;
    std::vector<NewsItem> news_cache_;

    struct DebounceEntry {
        uint32_t last_trigger = 0;
    };
    std::unordered_map<std::string, DebounceEntry> debounce_;
};

}  // namespace finance
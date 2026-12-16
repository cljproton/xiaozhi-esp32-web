#include "device_finance.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <algorithm>
#include <sstream>
#include "settings.h"

namespace finance {

static const char* TAG = "DeviceFinance";

DeviceFinance::~DeviceFinance() {
    Stop();
}

void DeviceFinance::Start() {
    LoadFromNVS();

    if (price_alert_enabled_ && poll_interval_sec_ > 0) {
        price_timer_ = xTimerCreate("fin_price", pdMS_TO_TICKS(poll_interval_sec_ * 1000),
                                    pdTRUE, this, PriceTimerCallback);
        if (price_timer_) xTimerStart(price_timer_, 0);
    }

    if (news_enabled_ && news_interval_sec_ > 0) {
        news_timer_ = xTimerCreate("fin_news", pdMS_TO_TICKS(news_interval_sec_ * 1000),
                                   pdTRUE, this, NewsTimerCallback);
        if (news_timer_) xTimerStart(news_timer_, 0);
    }

    ESP_LOGI(TAG, "Started: price_interval=%ds news_interval=%ds watch_count=%zu",
             poll_interval_sec_, news_interval_sec_, watch_list_.size());
}

void DeviceFinance::Stop() {
    if (price_timer_) {
        xTimerStop(price_timer_, 0);
        xTimerDelete(price_timer_, 0);
        price_timer_ = nullptr;
    }
    if (news_timer_) {
        xTimerStop(news_timer_, 0);
        xTimerDelete(news_timer_, 0);
        news_timer_ = nullptr;
    }
}

void DeviceFinance::AddWatch(const WatchItem& item) {
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
    if (watch_list_.size() >= (size_t)kMaxWatch) return;
    for (const auto& w : watch_list_) {
        if (w.thscode == item.thscode) return;
    }
    WatchItem w = item;
    w.added_at = (uint32_t)time(nullptr);
    watch_list_.push_back(w);
    SaveToNVS();
}

void DeviceFinance::RemoveWatch(const std::string& thscode) {
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
    watch_list_.erase(std::remove_if(watch_list_.begin(), watch_list_.end(),
                                     [&](const WatchItem& w) { return w.thscode == thscode; }),
                      watch_list_.end());
    debounce_.erase(thscode);
    SaveToNVS();
}

void DeviceFinance::UpdateWatch(const std::string& thscode, const WatchItem& item) {
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
    for (auto& w : watch_list_) {
        if (w.thscode == thscode) {
            w.name = item.name;
            w.alert_up_pct = item.alert_up_pct;
            w.alert_down_pct = item.alert_down_pct;
            w.alert_up_price = item.alert_up_price;
            w.alert_down_price = item.alert_down_price;
            w.enabled = item.enabled;
            break;
        }
    }
    SaveToNVS();
}

std::vector<WatchItem> DeviceFinance::GetWatchList() const {
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
    return watch_list_;
}

bool DeviceFinance::LoadFromNVS() {
    Settings settings("finance", true);
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
    watch_list_.clear();

    for (int i = 0; i < kMaxWatch; ++i) {
        std::string key = std::string(kNvsPrefix) + std::to_string(i);
        std::string json = settings.GetString(key, "");
        if (json.empty()) continue;

        cJSON* root = cJSON_Parse(json.c_str());
        if (!root) continue;

        WatchItem w;
        cJSON* t = cJSON_GetObjectItem(root, "thscode");
        cJSON* n = cJSON_GetObjectItem(root, "name");
        cJSON* u = cJSON_GetObjectItem(root, "up_pct");
        cJSON* d = cJSON_GetObjectItem(root, "down_pct");
        cJSON* up = cJSON_GetObjectItem(root, "up_price");
        cJSON* dp = cJSON_GetObjectItem(root, "down_price");
        cJSON* en = cJSON_GetObjectItem(root, "enabled");
        cJSON* at = cJSON_GetObjectItem(root, "added_at");

        if (cJSON_IsString(t)) w.thscode = t->valuestring;
        if (cJSON_IsString(n)) w.name = n->valuestring;
        if (cJSON_IsNumber(u)) w.alert_up_pct = (float)u->valuedouble;
        if (cJSON_IsNumber(d)) w.alert_down_pct = (float)d->valuedouble;
        if (cJSON_IsNumber(up)) w.alert_up_price = (float)up->valuedouble;
        if (cJSON_IsNumber(dp)) w.alert_down_price = (float)dp->valuedouble;
        if (cJSON_IsBool(en)) w.enabled = cJSON_IsTrue(en);
        if (cJSON_IsNumber(at)) w.added_at = (uint32_t)at->valueint;

        if (!w.thscode.empty()) watch_list_.push_back(w);
        cJSON_Delete(root);
    }
    ESP_LOGI(TAG, "Loaded %zu watch items from NVS", watch_list_.size());
    return true;
}

void DeviceFinance::SaveToNVS() {
    Settings settings("finance", true);
    std::lock_guard<std::recursive_mutex> lock(watch_mutex_);

    for (int i = 0; i < kMaxWatch; ++i) {
        std::string key = std::string(kNvsPrefix) + std::to_string(i);
        if (i < (int)watch_list_.size()) {
            const auto& w = watch_list_[i];
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "thscode", w.thscode.c_str());
            cJSON_AddStringToObject(root, "name", w.name.c_str());
            cJSON_AddNumberToObject(root, "up_pct", w.alert_up_pct);
            cJSON_AddNumberToObject(root, "down_pct", w.alert_down_pct);
            cJSON_AddNumberToObject(root, "up_price", w.alert_up_price);
            cJSON_AddNumberToObject(root, "down_price", w.alert_down_price);
            cJSON_AddBoolToObject(root, "enabled", w.enabled);
            cJSON_AddNumberToObject(root, "added_at", w.added_at);
            char* json = cJSON_PrintUnformatted(root);
            if (json) {
                settings.SetString(key, json);
                cJSON_free(json);
            }
            cJSON_Delete(root);
        } else {
            settings.EraseKey(key);
        }
    }
}

void DeviceFinance::PriceTimerCallback(TimerHandle_t timer) {
    auto* self = static_cast<DeviceFinance*>(pvTimerGetTimerID(timer));
    if (self) self->OnPriceTimer();
}

void DeviceFinance::OnPriceTimer() {
    if (!price_alert_enabled_) return;

    std::vector<std::string> symbols;
    {
        std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
        for (const auto& w : watch_list_) {
            if (w.enabled) symbols.push_back(w.thscode);
        }
    }
    if (symbols.empty()) return;

    if (!snapshot_cb_) {
        ESP_LOGW(TAG, "Snapshot callback not set");
        return;
    }

    std::vector<std::string> snapshots_json;
    std::string err;
    if (!snapshot_cb_(symbols, &snapshots_json, &err)) {
        ESP_LOGW(TAG, "Snapshot failed: %s", err.c_str());
        return;
    }

    CheckAlerts(symbols, snapshots_json);
}

void DeviceFinance::CheckAlerts(const std::vector<std::string>& symbols,
                                const std::vector<std::string>& snapshots_json) {
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    for (size_t i = 0; i < symbols.size() && i < snapshots_json.size(); ++i) {
        const std::string& sym = symbols[i];
        const std::string& json = snapshots_json[i];

        WatchItem* watch = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
            for (auto& w : watch_list_) {
                if (w.thscode == sym && w.enabled) {
                    watch = &w;
                    break;
                }
            }
        }
        if (!watch) continue;

        cJSON* root = cJSON_Parse(json.c_str());
        if (!root) continue;

        cJSON* data = cJSON_GetObjectItem(root, "data");
        cJSON* item = data ? cJSON_GetObjectItem(data, "item") : nullptr;
        cJSON* arr = (item && cJSON_IsArray(item)) ? item : nullptr;
        if (!arr) {
            cJSON_Delete(root);
            continue;
        }

        cJSON* first = cJSON_GetArrayItem(arr, 0);
        if (!first) {
            cJSON_Delete(root);
            continue;
        }

        cJSON* price = cJSON_GetObjectItem(first, "last_price");
        cJSON* pct = cJSON_GetObjectItem(first, "price_change_ratio_pct");
        cJSON* name = cJSON_GetObjectItem(first, "name");

        float last_price = cJSON_IsNumber(price) ? (float)price->valuedouble : 0;
        float pct_change = cJSON_IsNumber(pct) ? (float)pct->valuedouble : 0;
        std::string display_name = cJSON_IsString(name) ? name->valuestring : watch->name;
        if (display_name.empty()) display_name = watch->thscode;

        bool triggered = false;
        std::ostringstream msg;

        if (watch->alert_up_pct > 0 && pct_change >= watch->alert_up_pct) {
            triggered = true;
            msg << "涨幅 " << pct_change << "%";
        }
        if (watch->alert_down_pct > 0 && pct_change <= -watch->alert_down_pct) {
            if (triggered) msg << " ";
            msg << "跌幅 " << -pct_change << "%";
            triggered = true;
        }
        if (watch->alert_up_price > 0 && last_price >= watch->alert_up_price) {
            if (triggered) msg << " ";
            msg << "价格达 " << last_price;
            triggered = true;
        }
        if (watch->alert_down_price > 0 && last_price <= watch->alert_down_price) {
            if (triggered) msg << " ";
            msg << "价格跌至 " << last_price;
            triggered = true;
        }

        if (triggered) {
            auto& deb = debounce_[sym];
            if (now - deb.last_trigger >= kDebounceMs) {
                deb.last_trigger = now;
                std::string text = display_name + msg.str() + "，现价 " + std::to_string(last_price);
                ESP_LOGI(TAG, "Alert: %s", text.c_str());
                if (speak_cb_) speak_cb_(text);
            }
        }

        cJSON_Delete(root);
    }
}

void DeviceFinance::NewsTimerCallback(TimerHandle_t timer) {
    auto* self = static_cast<DeviceFinance*>(pvTimerGetTimerID(timer));
    if (self) self->OnNewsTimer();
}

void DeviceFinance::OnNewsTimer() {
    if (!news_enabled_) return;

    std::vector<std::string> symbols;
    {
        std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
        for (const auto& w : watch_list_) {
            if (w.enabled) symbols.push_back(w.thscode);
        }
    }
    if (symbols.empty() || !news_cb_) return;

    news_cb_(symbols, [this](const std::vector<NewsItem>& items, const std::string& err) {
        if (!err.empty()) {
            ESP_LOGW(TAG, "News fetch failed: %s", err.c_str());
            return;
        }
        {
            std::lock_guard<std::recursive_mutex> lock(watch_mutex_);
            news_cache_ = items;
        }
        SpeakNewsItems(items);
    });
}

void DeviceFinance::SpeakNewsItems(const std::vector<NewsItem>& items) {
    if (!speak_cb_) return;
    size_t count = std::min<size_t>(3, items.size());
    for (size_t i = 0; i < count; ++i) {
        std::string text = items[i].symbol + "相关新闻：" + items[i].title;
        ESP_LOGI(TAG, "Speak news: %s", text.c_str());
        speak_cb_(text);
        vTaskDelay(pdMS_TO_TICKS(500));  // 间隔 0.5s 避免 TTS 堵塞
    }
}

}  // namespace finance
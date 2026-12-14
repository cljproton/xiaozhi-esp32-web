#include "web_auth.h"

#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <sstream>
#include <esp_log.h>
#include <esp_timer.h>

namespace web_auth {

namespace {

constexpr const char* kPasswordNamespace = "web_auth";
constexpr const char* kPasswordKey = "password";
constexpr const char* TAG = "WebAuth";

std::string cached_password_;
std::mutex password_mutex_;

char HexDigit(unsigned char v) { return v < 10 ? '0' + v : 'a' + (v - 10); }

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string HexEncode(const std::string& input) {
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        out.push_back(HexDigit(c >> 4));
        out.push_back(HexDigit(c & 0x0f));
    }
    return out;
}

std::string HexDecode(const std::string& input) {
    if (input.size() % 2 != 0) return "";
    std::string out;
    out.reserve(input.size() / 2);
    for (size_t i = 0; i < input.size(); i += 2) {
        int hi = HexValue(input[i]);
        int lo = HexValue(input[i + 1]);
        if (hi < 0 || lo < 0) return "";
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

int64_t NowSec() {
    return esp_timer_get_time() / 1000000;
}

std::string GenerateRandomHex(size_t bytes) {
    static std::mt19937_64 rng([]{
        uint64_t seed = esp_timer_get_time();
        uint32_t hw_rand = 0;
        esp_fill_random(&hw_rand, sizeof(hw_rand));
        return std::mt19937_64(seed ^ hw_rand);
    }());
    std::uniform_int_distribution<uint8_t> dist(0, 255);
    std::string out;
    out.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; ++i) {
        uint8_t b = dist(rng);
        out.push_back(HexDigit(b >> 4));
        out.push_back(HexDigit(b & 0x0f));
    }
    return out;
}

// Cookie format: session_id|password_hash|created_at|last_access
// All hex encoded, separated by |
bool ParseSessionCookie(const std::string& cookie, std::string* out_session_id, std::string* out_password_hash, int64_t* out_created, int64_t* out_last_access) {
    if (cookie.empty()) return false;
    
    std::string decoded = HexDecode(cookie);
    size_t pos1 = decoded.find('|');
    if (pos1 == std::string::npos) return false;
    size_t pos2 = decoded.find('|', pos1 + 1);
    if (pos2 == std::string::npos) return false;
    size_t pos3 = decoded.find('|', pos2 + 1);
    if (pos3 == std::string::npos) return false;
    
    *out_session_id = decoded.substr(0, pos1);
    *out_password_hash = decoded.substr(pos1 + 1, pos2 - pos1 - 1);
    *out_created = std::stoll(decoded.substr(pos2 + 1, pos3 - pos2 - 1));
    *out_last_access = std::stoll(decoded.substr(pos3 + 1));
    return true;
}

std::string BuildSessionCookie(const std::string& session_id, const std::string& password_hash, int64_t created, int64_t last_access) {
    std::string plain = session_id + "|" + password_hash + "|" + std::to_string(created) + "|" + std::to_string(last_access);
    return HexEncode(plain);
}

}  // namespace

std::string GetPassword() {
    std::lock_guard<std::mutex> lock(password_mutex_);
    if (!cached_password_.empty()) {
        return cached_password_;
    }
    Settings settings(kPasswordNamespace, false);
    cached_password_ = settings.GetString(kPasswordKey, kDefaultPassword);
    if (cached_password_.empty()) {
        cached_password_ = kDefaultPassword;
    }
    return cached_password_;
}

bool IsDefaultPassword() { return GetPassword() == kDefaultPassword; }

bool CheckPassword(const std::string& password) { return password == GetPassword(); }

bool ChangePassword(const std::string& old_password, const std::string& new_password) {
    std::lock_guard<std::mutex> lock(password_mutex_);
    if (new_password.empty() || new_password.size() > 64) {
        return false;
    }
    std::string current = cached_password_;
    if (current.empty()) {
        Settings settings(kPasswordNamespace, false);
        current = settings.GetString(kPasswordKey, kDefaultPassword);
        if (current.empty()) current = kDefaultPassword;
    }
    if (old_password != current || new_password == current) {
        return false;
    }
    Settings settings(kPasswordNamespace, true);
    settings.SetString(kPasswordKey, new_password);
    cached_password_ = new_password;
    ESP_LOGI(TAG, "Web UI password changed");
    return true;
}

std::string EncodeCookieValue(const std::string& password) {
    return HexEncode(password);
}

std::string DecodeCookieValue(const std::string& value) {
    return HexDecode(value);
}

// Create a new session cookie (stateless - all data in cookie)
std::string CreateSessionCookie(const std::string& password) {
    std::string session_id = GenerateRandomHex(16);  // 128 bits
    std::string password_hash = HexEncode(password);
    int64_t now = NowSec();
    return BuildSessionCookie(session_id, password_hash, now, now);
}

bool ValidateSessionCookie(const std::string& cookie, const std::string& password) {
    std::string session_id, password_hash;
    int64_t created, last_access;
    
    if (!ParseSessionCookie(cookie, &session_id, &password_hash, &created, &last_access)) {
        return false;
    }
    
    std::string expected_hash = HexEncode(password);
    if (password_hash != expected_hash) {
        return false;
    }
    
    int64_t now = NowSec();
    if (now - last_access > kSessionIdleTimeoutSec) {
        ESP_LOGI(TAG, "Session expired (idle timeout)");
        return false;
    }
    if (now - created > kSessionAbsoluteTimeoutSec) {
        ESP_LOGI(TAG, "Session expired (absolute timeout)");
        return false;
    }
    
    return true;
}

std::string UpdateSessionCookieAccess(const std::string& cookie) {
    std::string session_id, password_hash;
    int64_t created, last_access;
    
    if (!ParseSessionCookie(cookie, &session_id, &password_hash, &created, &last_access)) {
        return cookie;
    }
    
    int64_t now = NowSec();
    return BuildSessionCookie(session_id, password_hash, created, now);
}

bool IsAuthorized(httpd_req_t* req) {
    if (req == nullptr) {
        return false;
    }
    // 1. Check Authorization header (Bearer token) - for API calls
    char header[160] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) == ESP_OK) {
        std::string auth(header);
        const std::string prefix = "Bearer ";
        if (auth.compare(0, prefix.size(), prefix) == 0) {
            return auth.substr(prefix.size()) == GetPassword();
        }
    }
    // 2. Check query parameter ?token= (for initial page load navigation)
    char query_buf[256] = {0};
    if (httpd_req_get_url_query_str(req, query_buf, sizeof(query_buf)) == ESP_OK) {
        std::string query(query_buf);
        if (!query.empty()) {
            size_t token_pos = query.find("token=");
            if (token_pos != std::string::npos) {
                size_t start = token_pos + 6;
                size_t end = query.find('&', start);
                std::string token = query.substr(start, end == std::string::npos ? std::string::npos : end - start);
                // URL decode
                std::string decoded;
                for (size_t i = 0; i < token.size(); ++i) {
                    if (token[i] == '%' && i + 2 < token.size()) {
                        int val = 0;
                        sscanf(token.substr(i + 1, 2).c_str(), "%2x", &val);
                        decoded.push_back(static_cast<char>(val));
                        i += 2;
                    } else if (token[i] == '+') {
                        decoded.push_back(' ');
                    } else {
                        decoded.push_back(token[i]);
                    }
                }
                if (!decoded.empty() && decoded == GetPassword()) {
                    return true;
                }
            }
        }
    }
    // 3. Check session cookie (HttpOnly, primary mechanism) - parse Cookie header manually
    char cookie_header[512] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie_header, sizeof(cookie_header)) == ESP_OK) {
        std::string cookie_str(cookie_header);
        // Parse cookies: name=value; name2=value2
        size_t pos = 0;
        while (pos < cookie_str.size()) {
            // Skip whitespace
            while (pos < cookie_str.size() && (cookie_str[pos] == ' ' || cookie_str[pos] == '\t')) pos++;
            if (pos >= cookie_str.size()) break;
            
            size_t name_start = pos;
            size_t name_end = cookie_str.find('=', pos);
            if (name_end == std::string::npos) break;
            std::string name = cookie_str.substr(name_start, name_end - name_start);
            
            size_t value_start = name_end + 1;
            size_t value_end = cookie_str.find(';', value_start);
            if (value_end == std::string::npos) value_end = cookie_str.size();
            std::string value = cookie_str.substr(value_start, value_end - value_start);
            
            if (name == kCookieName && !value.empty()) {
                if (ValidateSessionCookie(value, GetPassword())) {
                    // Update last access time in cookie
                    std::string new_cookie = UpdateSessionCookieAccess(value);
                    // Set updated cookie in response
                    static thread_local std::string updated_cookie;
                    updated_cookie = std::string(kCookieName) + "=" + new_cookie +
                                     "; Path=/; HttpOnly; SameSite=Lax; Max-Age=604800";
                    httpd_resp_set_hdr(req, "Set-Cookie", updated_cookie.c_str());
                    return true;
                }
            }
            
            pos = value_end + 1;
        }
    }
    return false;
}

void SetCookie(httpd_req_t* req, const std::string& password) {
    std::string session_cookie = CreateSessionCookie(password);
    
    static thread_local std::string cookie;
    cookie = std::string(kCookieName) + "=" + session_cookie +
             "; Path=/; HttpOnly; SameSite=Lax; Max-Age=604800";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    
    // Also set CSRF token cookie (JS-readable for double-submit pattern)
    SetCsrfCookie(req);
}

void ClearCookie(httpd_req_t* req) {
    static thread_local std::string cookie;
    cookie = std::string(kCookieName) + "=; Path=/; Max-Age=0";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    
    ClearCsrfCookie(req);
}

void RedirectToLogin(httpd_req_t* req, const std::string& next) {
    std::string encoded;
    for (char c : next) {
        if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') {
            encoded.push_back(c);
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned char>(c));
            encoded += buf;
        }
    }
    std::string location = "/login?next=" + encoded;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location.c_str());
    httpd_resp_send(req, "", 0);
}

// CSRF Protection - Double-submit cookie pattern
std::string GenerateCsrfToken() {
    return GenerateRandomHex(16);
}

bool ValidateCsrfToken(const std::string& token) {
    return !token.empty() && token.size() == 32;
}

void SetCsrfCookie(httpd_req_t* req) {
    static thread_local std::string csrf_token = GenerateCsrfToken();
    static thread_local std::string cookie;
    cookie = std::string(kCsrfCookieName) + "=" + csrf_token +
             "; Path=/; SameSite=Lax; Max-Age=604800";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
}

void ClearCsrfCookie(httpd_req_t* req) {
    static thread_local std::string cookie;
    cookie = std::string(kCsrfCookieName) + "=; Path=/; Max-Age=0";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
}

}  // namespace web_auth
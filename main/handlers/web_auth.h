#pragma once

#include <esp_http_server.h>

#include <string>

// 网页端统一鉴权：HttpOnly Cookie 为主，Bearer 头兼容脚本调用。
// 会话状态编码在 Cookie 中（stateless），包含：session_id|password_hash|created_at|last_access
namespace web_auth {

constexpr const char* kCookieName = "xiaozhi_session";
constexpr const char* kCsrfCookieName = "xiaozhi_csrf";
constexpr const char* kDefaultPassword = "xiaozhi";

// Session configuration (validated from cookie)
constexpr int kSessionIdleTimeoutSec = 1800;    // 30 min idle
constexpr int kSessionAbsoluteTimeoutSec = 28800; // 8 hours absolute

std::string GetPassword();
bool IsDefaultPassword();
bool CheckPassword(const std::string& password);
bool ChangePassword(const std::string& old_password, const std::string& new_password);
bool IsAuthorized(httpd_req_t* req);
std::string EncodeCookieValue(const std::string& password);
std::string DecodeCookieValue(const std::string& value);
void SetCookie(httpd_req_t* req, const std::string& password);
void ClearCookie(httpd_req_t* req);
void RedirectToLogin(httpd_req_t* req, const std::string& next);

// CSRF protection
std::string GenerateCsrfToken();
bool ValidateCsrfToken(const std::string& token);
void SetCsrfCookie(httpd_req_t* req);
void ClearCsrfCookie(httpd_req_t* req);

}  // namespace web_auth

// SPDX-License-Identifier: MIT
// About-dialog data and allow-listed external URL opening. /api/app-info is
// read-only; /api/open-url only accepts http(s) URLs with a non-empty host,
// never file:/javascript:/data: or other schemes (platform::open_url hands the
// target to the OS shell, so the allow-list is the only guard).
#pragma once

#include "httplib.h"
#include "platform/open_external.h"
#include "util/platform.h"
#include "version.h"

#include <cstddef>
#include <exception>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace kforge::api
{

inline void register_app_info_route(httplib::Server& server)
{
    server.Get("/api/app-info",
               [](const httplib::Request&, httplib::Response& response)
               {
                   nlohmann::json result = {{"ok", true}};
                   try
                   {
                       result["version"] = kforge::kAppVersion;
                       result["log_dir"] = kforge::util::get_data_dir();
                   }
                   catch (const std::exception& error)
                   {
                       // The About dialog treats missing fields as "unknown";
                       // keep the shape stable instead of failing the request.
                       result["error"] = std::string("Could not resolve application info: ") +
                                         error.what();
                   }
                   response.set_content(result.dump(), "application/json");
               });
}

/// Only http(s) with a non-empty authority, no whitespace/control characters.
inline bool is_allowed_external_url(const std::string& url)
{
    static constexpr std::size_t kMaxUrlLength = 2048;
    if (url.empty() || url.size() > kMaxUrlLength) return false;
    for (const char c : url)
    {
        const auto value = static_cast<unsigned char>(c);
        if (value <= 0x20 || value == 0x7F) return false;
    }
    const std::string https = "https://";
    const std::string http = "http://";
    std::string lower;
    lower.reserve(url.size());
    for (const char c : url)
        lower += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    const std::string* scheme = nullptr;
    if (lower.rfind(https, 0) == 0) scheme = &https;
    else if (lower.rfind(http, 0) == 0) scheme = &http;
    if (scheme == nullptr) return false;
    std::size_t authority_end = url.find_first_of("/?#", scheme->size());
    if (authority_end == std::string::npos) authority_end = url.size();
    const std::string authority = url.substr(scheme->size(), authority_end - scheme->size());
    // Userinfo ("user:pass@host") is not needed by the app; reject instead of
    // parsing it so the remaining authority must look like a host[:port].
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    return true;
}

inline void register_open_url_route(
    httplib::Server& server,
    std::function<bool(const std::string&)> open_url = platform::open_url)
{
    server.Post("/api/open-url",
                [open_url = std::move(open_url)](const httplib::Request& request,
                                                 httplib::Response& response)
                {
                    nlohmann::json result;
                    try
                    {
                        const auto body = nlohmann::json::parse(request.body, nullptr, false);
                        const std::string url = body.is_object() && body.contains("url") &&
                                                        body["url"].is_string()
                                                    ? body["url"].get<std::string>()
                                                    : std::string();
                        if (!is_allowed_external_url(url))
                        {
                            result = {{"ok", false}, {"error", "URL is not allowed"}};
                        }
                        else
                        {
                            const bool opened = open_url(url);
                            result["ok"] = opened;
                            if (!opened) result["error"] = "Could not open the URL";
                        }
                    }
                    catch (const std::exception& error)
                    {
                        result = {{"ok", false},
                                  {"error", std::string("Could not open the URL: ") + error.what()}};
                    }
                    response.set_content(result.dump(), "application/json");
                });
}

}  // namespace kforge::api

// SPDX-License-Identifier: MIT
#pragma once

#include "httplib.h"
#include "platform/open_external.h"
#include "util/platform.h"

#include <exception>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace kforge::api
{

inline void register_log_directory_route(
    httplib::Server& server,
    std::function<bool(const std::string&)> open_directory = platform::open_directory)
{
    server.Post("/api/open-log-dir",
                [open_directory = std::move(open_directory)](const httplib::Request&,
                                                            httplib::Response& response)
                {
                    nlohmann::json result;
                    try
                    {
                        const bool opened = open_directory(util::get_data_dir());
                        result["ok"] = opened;
                        if (!opened)
                            result["error"] = "Could not open the log directory";
                    }
                    catch (const std::exception& error)
                    {
                        result = {{"ok", false},
                                  {"error", std::string("Could not open the log directory: ") +
                                                error.what()}};
                    }
                    response.set_content(result.dump(), "application/json");
                });
}

}  // namespace kforge::api

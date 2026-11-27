#include "interface/api/event_hub.h"
#include "third_party/httplib.h"

#include <chrono>
#include <memory>
#include <string_view>

namespace kforge::api
{

void register_event_route(httplib::Server& server, std::shared_ptr<EventHub> hub,
                          std::function<void()> on_activity)
{
    // cpp-httplib provides at least eight workers. Four long-lived streams
    // leave four workers for reads, cancellation and shutdown.
    server.Get("/api/events", [hub, on_activity = std::move(on_activity)](const httplib::Request& req, httplib::Response& response)
    {
        auto subscriber = hub->subscribe();
        if (!subscriber)
        {
            response.status = 503;
            response.set_content(R"({"error":"Event stream capacity reached"})", "application/json");
            return;
        }
        if (on_activity)
            on_activity();
        const auto is_closed = req.is_connection_closed;
        auto last_sent = std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::now());
        response.set_header("Cache-Control", "no-cache");
        response.set_chunked_content_provider("text/event-stream",
            [hub, subscriber, on_activity, is_closed, last_sent](size_t offset, httplib::DataSink& sink)
            {
                if ((is_closed && is_closed()) || !sink.is_writable())
                    return false;
                if (offset == 0)
                {
                    constexpr std::string_view hello = "retry: 1500\n: connected\n\n";
                    *last_sent = std::chrono::steady_clock::now();
                    if (on_activity)
                        on_activity();
                    return sink.write(hello.data(), hello.size());
                }
                while (true)
                {
                    auto [status, frame] = hub->wait_event(subscriber, std::chrono::milliseconds(500));
                    if (status == EventHub::WaitResult::Closed)
                    {
                        sink.done();
                        return false;
                    }
                    if ((is_closed && is_closed()) || !sink.is_writable())
                        return false;
                    if (status == EventHub::WaitResult::Event)
                    {
                        *last_sent = std::chrono::steady_clock::now();
                        if (on_activity)
                            on_activity();
                        return sink.write(frame.data(), frame.size());
                    }
                    if (std::chrono::steady_clock::now() - *last_sent >= std::chrono::seconds(10))
                    {
                        constexpr std::string_view keepalive = ": keepalive\n\n";
                        *last_sent = std::chrono::steady_clock::now();
                        if (on_activity)
                            on_activity();
                        return sink.write(keepalive.data(), keepalive.size());
                    }
                }
            },
            [hub, subscriber, on_activity](bool)
            {
                // Refresh heartbeat BEFORE dropping the active subscriber count so
                // the grace period begins from the exact disconnect moment with no gap.
                if (on_activity)
                    on_activity();
                hub->unsubscribe(subscriber);
            });
    });
}

}  // namespace kforge::api

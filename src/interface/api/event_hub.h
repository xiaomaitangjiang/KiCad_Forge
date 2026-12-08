#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib { class Server; }

namespace kforge::api
{

class EventHub
{
    struct Event
    {
        std::string key;
        std::string frame;
    };

public:
    class Subscription
    {
        friend class EventHub;
        std::deque<std::shared_ptr<const Event>> pending_;
        bool closed_{};
    };

    explicit EventHub(std::string instance, std::size_t max_subscribers = 4, std::size_t max_pending = 64)
        : instance_(std::move(instance)), max_subscribers_(max_subscribers), max_pending_(max_pending)
    {
    }

    enum class WaitResult { Event, Timeout, Closed };

    std::shared_ptr<Subscription> subscribe()
    {
        std::lock_guard lock(mutex_);
        std::erase_if(subscribers_, [](const auto& weak) {
            auto sub = weak.lock();
            return !sub || sub->closed_;
        });
        if (closed_ || subscribers_.size() >= max_subscribers_)
            return {};
        auto subscription = std::make_shared<Subscription>();
        subscribers_.push_back(subscription);
        return subscription;
    }

    void publish(std::string_view name, const nlohmann::json& data, std::string coalesce = {})
    {
        const auto payload = data.dump();
        {
            std::lock_guard lock(mutex_);
            if (closed_)
                return;
            if (coalesce == "data.changed")
            {
                const auto version = data.value("data_revision", int64_t{});
                if (version <= revision_)
                    return;
                revision_ = version;
            }
            auto frame = "id: " + instance_ + ":" + std::to_string(++sequence_) + "\nevent: ";
            frame += name;
            frame += "\ndata: " + payload + "\n\n";
            const auto event = std::make_shared<const Event>(Event{std::move(coalesce), std::move(frame)});
            for (const auto& weak : subscribers_)
            {
                const auto sub = weak.lock();
                if (!sub || sub->closed_)
                    continue;
                if (!event->key.empty())
                    std::erase_if(sub->pending_, [&](const auto& old) { return old->key == event->key; });
                if (sub->pending_.size() >= max_pending_)
                {
                    sub->closed_ = true;
                    sub->pending_.clear();
                }
                else
                    sub->pending_.push_back(event);
            }
        }
        changed_.notify_all();
    }

    std::pair<WaitResult, std::string> wait_event(const std::shared_ptr<Subscription>& subscription,
                                                  std::chrono::milliseconds interval)
    {
        std::unique_lock lock(mutex_);
        changed_.wait_for(lock, interval, [&] {
            return closed_ || subscription->closed_ || !subscription->pending_.empty();
        });
        if (closed_ || subscription->closed_)
            return {WaitResult::Closed, {}};
        if (subscription->pending_.empty())
            return {WaitResult::Timeout, {}};
        auto event = subscription->pending_.front();
        subscription->pending_.pop_front();
        lock.unlock();
        return {WaitResult::Event, event->frame};
    }

    std::optional<std::string> next(const std::shared_ptr<Subscription>& subscription,
                                    std::chrono::milliseconds interval)
    {
        auto [status, frame] = wait_event(subscription, interval);
        if (status == WaitResult::Closed)
            return std::nullopt;
        if (status == WaitResult::Timeout)
            return ": keepalive\n\n";
        return std::move(frame);
    }

    void unsubscribe(const std::shared_ptr<Subscription>& subscription)
    {
        {
            std::lock_guard lock(mutex_);
            if (subscription)
            {
                subscription->closed_ = true;
                subscription->pending_.clear();
            }
            std::erase_if(subscribers_, [](const auto& weak) {
                auto sub = weak.lock();
                return !sub || sub->closed_;
            });
        }
        changed_.notify_all();
    }

    std::size_t active_subscribers() const
    {
        std::lock_guard lock(mutex_);
        std::size_t count = 0;
        for (const auto& weak : subscribers_)
        {
            auto sub = weak.lock();
            if (sub && !sub->closed_)
                ++count;
        }
        return count;
    }

    void close()
    {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        changed_.notify_all();
    }

private:
    std::string instance_;
    std::size_t max_subscribers_;
    std::size_t max_pending_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::weak_ptr<Subscription>> subscribers_;
    std::uint64_t sequence_{};
    int64_t revision_{-1};
    bool closed_{};
};

void register_event_route(httplib::Server& server, std::shared_ptr<EventHub> hub,
                          std::function<void()> on_activity = {});

}  // namespace kforge::api

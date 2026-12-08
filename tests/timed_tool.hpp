#pragma once

#include <atomic>
#include <future>
#include <system_error>

namespace fixture {
// A downstream Wuwe tool can report its deadline before the callback exits.
class TimedTool {
public:
    TimedTool();
    ~TimedTool();
    bool resultReady() const;
    bool callbackActive() const { return active_.load(); }
    std::error_code result() const { return result_.get(); }
    void releaseAndJoin();
private:
    std::atomic<bool> active_{false};
    std::promise<void> release_;
    std::shared_future<std::error_code> result_;
    std::future<void> worker_;
};
}

#pragma once

#include "workflow_ports.hpp"
#include <QObject>
#include <functional>
#include <future>
#include <optional>
#include <type_traits>
#include <utility>

struct OwnerPortWork : QObject {
    explicit OwnerPortWork(std::function<bool()> cancelled) : cancelled(std::move(cancelled)) {}

    std::function<bool()> cancelled;

    void checkAdmission() const
    {
        using namespace plugin_runtime;
        if (cancelled()) throw PortFailure{makeError(ErrorCode::OperationCancelled, "Agent Run cancelled")};
        if (operation_) throw PortFailure{makeError(ErrorCode::ConfigConflict, "Previous Agent service call still active")};
    }

    // The owner returns on admission. The worker waits separately for the service task and its callbacks.
    template<typename F> auto onOwner(F fn)
    {
        std::packaged_task<std::invoke_result_t<F>()> call(std::move(fn));
        auto result = call.get_future();
        if (!QMetaObject::invokeMethod(this, [&call] { call(); }, Qt::BlockingQueuedConnection)) {
            using namespace plugin_runtime;
            throw PortFailure{makeError(ErrorCode::SchedulerClosed, "Cannot reach Agent owner")};
        }
        return result.get();
    }

    template<typename Submit, typename F> auto invoke(Submit submit, F collect, std::function<void()> settled = {})
    {
        using namespace plugin_runtime;
        using Value = std::invoke_result_t<F>;
        auto promise = std::make_shared<std::promise<Value>>();
        auto receipt = promise->get_future();
        deliver_ = [promise, collect = std::move(collect), settled = std::move(settled)](const Result<void>& result) {
            try {
                if (settled) settled();
                if (!result.hasValue()) throw PortFailure{result.error()};
                promise->set_value(collect());
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        };
        // Establish the drain path before the provider can call into the work object.
        operation_.emplace(submit());
        settlePort();
        return receipt;
    }

    void settlePort()
    {
        if (!operation_) return;
        const auto settled = operation_->tryResult();
        if (!settled) return;
        operation_.reset();
        auto notify = std::move(deliver_);
        notify(*settled);
    }

private:
    std::optional<plugin_runtime::Task<void>> operation_;
    std::function<void(const plugin_runtime::Result<void>&)> deliver_;
};

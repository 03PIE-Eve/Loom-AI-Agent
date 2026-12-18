/** @file agent_lifecycle.cpp
 * @brief 无模型、无 Harness 时真实 Agent 的等待、撤回与重新挂载。
 */
#include "service.hpp"
#include <plugin_runtime/testing/fixture.hpp>
#include <QCoreApplication>
#include <iostream>
#include <stdexcept>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

/** @brief 缺依赖的功能必须保持等待，不能使根实例失败或过早发布编排端口。 */
pr::Context checkWaiting(pr::testing::Fixture& app, const pr::Instance& agent)
{
    app.drain().value();
    const auto active = agent.whenActiveAfter().tryResult();
    CHECK(active && active->hasValue());
    const auto root = active->value().identity().value().instance;
    const auto tree = app.kernel.lifecycleSnapshot().value();
    CHECK(tree.instances.size() > 1 && tree.bindings.empty());
    for (const auto& instance : tree.instances) {
        CHECK(!instance.quarantined && !instance.deliveryBlocked);
        CHECK(instance.committedLeases == 0);
        if (instance.instance == root) {
            CHECK(instance.state == pr::InstanceState::Active && !instance.error);
        } else {
            CHECK(instance.parent == root && instance.state == pr::InstanceState::Pending);
            CHECK(instance.error == pr::ErrorCode::DependencyMissing);
        }
    }
    CHECK(!app.kernel.services().find<AgentPort>({agentKey}).hasValue());
    return active->value();
}
} // namespace

/** @brief 清理等待中的子树再重挂，旧上下文始终失效。 */
int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    try {
        pr::testing::Fixture app;
        auto definition = app.kernel.registerPlugin("agent", activateAgent).value();
        auto agent = app.kernel.mount(definition).value();
        const auto previous = checkWaiting(app, agent);
        const auto stopped = agent.stop();
        app.drain().value();
        const auto report = stopped.tryResult();
        CHECK(report && report->hasValue() && report->value().quiescent && report->value().errors.empty());
        CHECK(app.kernel.lifecycleSnapshot().value().instances.empty());
        CHECK(!previous.identity().hasValue());
        const auto current = checkWaiting(app, app.kernel.remount(agent).value());
        CHECK(current.identity().hasValue() && !previous.identity().hasValue());
        app.finish().value();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

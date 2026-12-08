#pragma once
#include <functional>
#include <string>

namespace loom_ai::delegation {
enum class Event { Started, Completed };
struct Hooks {
    std::function<bool()> cancelled;
    std::function<void(Event, const std::string&)> update;
    std::function<std::string(const std::string&)> review;
};

// Invoked off the Qt owner. Retains the Wuwe executor until native exit.
std::string run(const std::string& parentId, const std::string& childId, const Hooks& hooks);
}

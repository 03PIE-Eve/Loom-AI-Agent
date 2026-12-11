#pragma once
#include <functional>
#include <string>

namespace loom_ai::delegation {
enum class Role { Reviewer, Summarizer };
enum class Event { Started, Completed };
struct Hooks {
    std::function<bool()> cancelled;
    std::function<void(Event, const std::string&)> update;
    std::function<std::string(const std::string&)> review;
};

const char* roleId(Role);

// Invoked off the Qt owner. Retains the Wuwe executor until native exit.
std::string run(Role, const std::string& parentId, const std::string& childId, const Hooks& hooks);
std::string run(const std::string& parentId, const std::string& childId, const Hooks& hooks);
}

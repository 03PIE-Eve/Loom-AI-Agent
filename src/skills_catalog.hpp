#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace loom_ai::ports { struct ToolDescription; }

namespace loom_ai::skills {
struct Projection {
    std::string id, version, title, activationHex, instructions;
};
struct Catalog {
    struct Entry {
        Projection advertised;
        std::function<Projection()> activate;
    };
    std::vector<Entry> entries;
    std::vector<std::string> diagnostics;
};
Catalog loadCatalog(const std::filesystem::path& directory);
Projection activateWorkspaceSearchSkill(const ports::ToolDescription& literal);
}

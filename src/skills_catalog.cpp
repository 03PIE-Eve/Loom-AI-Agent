#include "skills_catalog.hpp"
#include <loom_ai/workspace_search_skill.hpp>
#include <loom_ai/workspace_search_tool.hpp>
#include <QJsonArray>
#include <QJsonDocument>
#include <wuwe/agent/skills/directory_skill_loader.hpp>
#include <wuwe/agent/skills/llm_adapter.hpp>
#include <wuwe/agent/tools/tool_contract.hpp>
#include <wuwe/common/sha256.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace loom_ai::skills {
namespace {
namespace ws = wuwe::agent::skills;
namespace wt = wuwe::agent::tools;
namespace fs = std::filesystem;
constexpr std::size_t textBudget = 24 * 1024;
constexpr std::size_t manifestBudget = 16 * 1024;
constexpr std::size_t maxPackages = 32;
constexpr std::size_t maxResources = 8;

struct Rejected : std::runtime_error { using std::runtime_error::runtime_error; };
using Pin = std::unique_ptr<void, decltype(&CloseHandle)>;

bool text(const std::string& value)
{
    return !value.empty() && value.size() <= textBudget &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0) &&
        std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 && c != 9 && c != 10 && c != 13; });
}

Pin pin(const fs::path& path, bool directory)
{
    // All ancestors remain pinned while Wuwe reopens the verified path.
    const auto handle = CreateFileW(path.c_str(), directory ? FILE_READ_ATTRIBUTES : GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw Rejected("Cannot pin Skill path for reading");
    Pin retained(handle, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        static_cast<bool>(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (!directory && info.nNumberOfLinks != 1)) throw Rejected("Skill path must be an ordinary unlinked entry");
    return retained;
}

bool directoryEntry(const fs::path& path)
{
    // Read attributes on the entry itself before any filesystem query that
    // might follow a reparse target, including a target on another volume.
    const auto attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        throw Rejected("Skill entries must be readable and must not be reparse points");
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string readManifest(HANDLE handle)
{
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart <= 0 || size.QuadPart > manifestBudget)
        throw Rejected("Invalid Skill manifest size");
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD received = 0;
    if (!ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &received, nullptr) || received != bytes.size())
        throw Rejected("Cannot read Skill manifest");
    return bytes;
}

bool ordinaryComponent(const fs::path& component)
{
    const auto name = component.native();
    if (name.empty() || name.back() == L'.' || name.back() == L' ' || name.find_first_of(L"<>:\"|?*") != std::wstring::npos ||
        std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 32; })) return false;
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto& c : stem) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        stem == L"CONIN$" || stem == L"CONOUT$" || stem == L"CLOCK$") return false;
    return !(stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
             std::wstring_view(L"0123456789¹²³").find(stem[3]) != std::wstring_view::npos);
}

std::vector<Pin> pinRoot(const fs::path& path)
{
    const auto drive = path.root_name().native();
    if (!path.is_absolute() || drive.size() != 2 || drive[1] != L':' ||
        !((drive[0] >= L'A' && drive[0] <= L'Z') || (drive[0] >= L'a' && drive[0] <= L'z')))
        throw Rejected("skillsDir requires an absolute local drive path");
    const auto type = GetDriveTypeW(path.root_path().c_str());
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK)
        throw Rejected("skillsDir requires a local volume");
    auto current = path.root_path();
    std::vector<Pin> pins;
    pins.push_back(pin(current, true));
    for (const auto& component : path.relative_path()) {
        if (component.empty()) continue; // trailing directory separator
        if (!ordinaryComponent(component)) throw Rejected("Invalid skillsDir component");
        current /= component;
        pins.push_back(pin(current, true));
    }
    return pins;
}

bool textMode(const std::string& mode) { return mode == "text/plain" || mode == "text/markdown"; }

void allowTextPackage(const ws::skill_manifest& manifest)
{
    const auto& d = manifest.descriptor;
    if (d.id == "loom.summary") throw Rejected("The built-in summary identity is reserved");
    if (d.id == ports::workspaceSearchSkillId) throw Rejected("The built-in workspace search skill identity is reserved");
    if (!manifest.tools.empty() || !manifest.capabilities.empty() || !manifest.knowledge.empty() ||
        !d.input_schema.empty() || !d.output_schema.empty() ||
        !std::all_of(d.input_modes.begin(), d.input_modes.end(), textMode) ||
        !std::all_of(d.output_modes.begin(), d.output_modes.end(), textMode))
        throw Rejected("Only text Skill packages and text Skill dependencies are supported");
    if (!text(d.name) || d.name.size() > 256 || d.name.find_first_of("\n\r\t") != std::string::npos)
        throw Rejected("Invalid Skill title");
    if (manifest.resources.size() > maxResources || manifest.resources.size() != manifest.instruction_resources.size())
        throw Rejected("Every Skill resource must be a listed instruction");
    for (const auto& resource : manifest.resources) {
        if (resource.kind != ws::skill_resource_kind::instructions || !textMode(resource.media_type))
            throw Rejected("Unsupported Skill resource");
    }
}

ws::skill_package_ptr loadLocal(const fs::path& directory, const ws::directory_skill_loader& loader)
{
    std::vector<Pin> pinned;
    if (!ordinaryComponent(directory.filename())) throw Rejected("Invalid Skill package path");
    pinned.push_back(pin(directory, true));
    auto manifestFile = pin(directory / L"skill.json", false);
    auto parsed = ws::try_parse_skill_manifest(readManifest(manifestFile.get()),
        {.max_manifest_bytes = manifestBudget, .max_string_bytes = 4096, .max_collection_items = 64, .max_json_depth = 16});
    if (!parsed) throw Rejected("Invalid Wuwe skill.json");
    allowTextPackage(*parsed.manifest);
    // Pin every declared path before calling the native reader. Changing a
    // file or substituting a junction between validation and read then fails.
    std::set<fs::path> paths;
    for (const auto& resource : parsed.manifest->resources) {
        auto current = directory;
        const auto relative = fs::u8path(resource.path);
        for (const auto& component : relative) {
            if (!ordinaryComponent(component)) throw Rejected("Invalid Skill resource path");
            current /= component;
            if (paths.insert(current).second)
                pinned.push_back(pin(current, current != directory / relative));
        }
    }
    // The Wuwe loader also walks directories to reject undeclared content.
    // Bound that walk and pin every observed directory until it returns.
    std::size_t count = 0;
    for (const auto& item : fs::recursive_directory_iterator(directory)) {
        if (++count > 64) throw Rejected("Too many Skill package entries");
        if (paths.contains(item.path()) || item.path() == directory / L"skill.json") continue;
        if (!directoryEntry(item.path())) throw Rejected("Undeclared Skill package file");
        pinned.push_back(pin(item.path(), true));
    }
    auto loaded = loader.load(directory.filename());
    if (!loaded) throw Rejected(std::string("Wuwe Skill loader: ") + ws::to_string(loaded.error));
    for (const auto& [id, resource] : loaded.package->resources())
        if (!text(resource.content)) throw Rejected("Skill instructions must be plain UTF-8 text");
    return loaded.package;
}

ws::skill_package_ptr embeddedSkill(ws::skill_descriptor skill, const std::string& body,
                                    std::vector<ws::skill_tool_requirement> tools = {})
{
    const auto sha = wuwe::common::sha256_hex(body);
    ws::skill_manifest manifest;
    manifest.descriptor = std::move(skill);
    manifest.tools = std::move(tools);
    manifest.instruction_resources = {"main"};
    ws::skill_resource_descriptor descriptor{.id = "main", .path = "SKILL.md",
        .kind = ws::skill_resource_kind::instructions, .media_type = "text/markdown", .size = body.size(), .sha256 = sha};
    manifest.resources = {descriptor};
    const ws::skill_provenance embedded{.trust = wuwe::agent::core::content_trust_level::application_trusted};
    return std::make_shared<const ws::skill_package>(std::move(manifest), embedded,
        std::map<std::string, ws::skill_resource>{{"main", {descriptor, body, sha}}});
}

ws::skill_package_ptr builtIn()
{
    return embeddedSkill({.id = "loom.summary", .name = "结构化摘要", .description = "整理用户本轮文字",
        .version = ws::semantic_version::parse("1.0.0")},
        "请将用户本轮提供的文字整理为结构化摘要。先写一句概述，再列出关键事实、行动项和待确认的问题。保留原文的不确定性。");
}

ws::skill_package_ptr workspaceSearchSkill()
{
    return embeddedSkill({.id = ports::workspaceSearchSkillId, .name = "工作区检索审阅", .description = "依据获准的工作区字面检索命中审阅文字",
        .version = ws::semantic_version::parse("1.0.0")},
        "使用 search_workspace_text 对用户本轮指定的内容发起一次单行字面检索，等待用户审批。"
        "将获准的节录作为审阅依据，列出要点和待确认的问题，引用相关的相对文件路径和行号。查询未命中或结果截断时注明。",
        {{.name = ports::workspaceSearchToolName}});
}

wt::tool_descriptor literalSearchDescriptor(const ports::ToolDescription& literal)
{
    const auto parameters = literal.function.value("parameters").toObject();
    const auto properties = parameters.value("properties").toObject();
    const auto query = properties.value("query").toObject();
    const auto& generation = literal.generation;
    const bool validGeneration = !generation.isEmpty() && generation.size() <= 256 && generation == generation.trimmed() &&
        generation.isValidUtf16() && std::none_of(generation.cbegin(), generation.cend(), [](QChar ch) {
            const auto category = ch.category();
            return category == QChar::Other_Control || category == QChar::Separator_Line || category == QChar::Separator_Paragraph;
        });
    const bool querySchema = query.value("type") == "string" &&
        (query.size() == 1 || (query.size() == 2 && query.value("description").isString()));
    if (!validGeneration || literal.name != ports::workspaceSearchToolName || literal.function.value("name") != literal.name ||
        parameters.size() != 4 || parameters.value("type") != "object" || parameters.value("additionalProperties") != false ||
        parameters.value("required") != QJsonArray{"query"} || properties.size() != 1 || !querySchema)
        throw Rejected("Workspace review requires the live literal search descriptor");
    return wt::descriptor_from_llm_tool({literal.name.toUtf8().toStdString(),
        literal.function.value("description").toString().toUtf8().toStdString(),
        QJsonDocument(parameters).toJson(QJsonDocument::Compact).toStdString()});
}

Projection project(const ws::skill_registry_snapshot& registry, const ws::skill_descriptor& d,
                   const std::optional<wt::tool_descriptor>& literal = {})
{
    const auto roots = ws::skill_resolution_request{.roots = {{d.id, ws::version_requirement::exact(d.version)}},
        .limits = {.max_roots = 1, .max_skills = 33, .max_depth = 16, .max_dependencies_per_skill = 16, .max_candidate_attempts = 512}};
    auto resolved = ws::skill_resolver().resolve(registry, roots);
    if (!resolved) throw Rejected("Wuwe could not resolve Skill dependencies");
    ws::skill_runtime_catalog catalog;
    if (literal) catalog.tools.push_back(*literal);
    const auto toolCount = catalog.tools.size();
    auto activated = ws::skill_activator().activate({.resolution = std::move(resolved), .catalog = std::move(catalog),
        .limits = {.max_packages = 33, .max_instruction_bytes = textBudget, .max_tools = toolCount, .max_capabilities = 0,
                   .max_knowledge_requirements = 0}});
    if (!activated || !activated.fingerprint.starts_with("sha256:")) throw Rejected("Wuwe Skill activation failed");
    if (activated.exposed_tools.size() != toolCount) throw Rejected("Wuwe activated an unexpected Skill tool set");
    if (literal) {
        const auto& exposed = activated.exposed_tools.front();
        if (exposed.name != literal->name || exposed.version != literal->version || exposed.input_schema != literal->input_schema)
            throw Rejected("Wuwe did not activate the actual literal search tool");
    }
    auto messages = ws::apply_skill_activation({}, activated, {.expose_activated_tools = false}).messages;
    std::string instructions;
    for (const auto& message : messages) {
        if (message.role != "system") throw Rejected("Unexpected Skill instruction trust");
        if (!instructions.empty()) instructions += "\n\n";
        instructions += message.content;
    }
    if (!text(instructions)) throw Rejected("Invalid or oversized Skill projection");
    return {d.id, d.version.string(), d.name, activated.fingerprint.substr(7), std::move(instructions)};
}
}

Catalog loadCatalog(const fs::path& directory)
{
    Catalog result;
    ws::skill_registry registry;
    const auto builtin = registry.register_package(builtIn());
    if (!builtin) throw std::logic_error("Failed to register built-in Skill");
    if (!directory.empty()) {
        try {
            auto pins = pinRoot(directory);
            ws::directory_skill_loader loader({.root = directory, .max_manifest_bytes = manifestBudget,
                .max_resource_bytes = textBudget, .max_package_bytes = manifestBudget + textBudget,
                .max_resources = maxResources, .trust = wuwe::agent::core::content_trust_level::application_trusted});
            std::map<std::pair<std::string, std::string>, ws::skill_package_ptr> candidates;
            std::size_t packages = 0, entries = 0;
            for (const auto& child : fs::directory_iterator(directory)) {
                if (++entries > 256) throw Rejected("Too many entries in skillsDir");
                try {
                    if (!directoryEntry(child.path())) continue;
                    if (++packages > maxPackages) break;
                    auto package = loadLocal(child.path(), loader);
                    const auto& d = package->descriptor();
                    auto [it, added] = candidates.try_emplace(std::pair{d.id, d.version.string()}, package);
                    if (!added) {
                        it->second.reset();
                        throw Rejected("Duplicate local Skill identity");
                    }
                } catch (const std::exception& e) {
                    const auto name = child.path().filename().u8string();
                    result.diagnostics.push_back(std::string(name.begin(), name.end()) + ": " + e.what());
                }
            }
            if (packages > maxPackages) throw Rejected("Too many local Skill packages");
            for (const auto& [key, package] : candidates)
                if (package && !registry.register_package(package)) result.diagnostics.push_back("Skill registration failed");
        } catch (const std::exception& e) { result.diagnostics.push_back(e.what()); }
    }
    const auto snapshot = registry.snapshot();
    for (const auto& package : snapshot.packages()) {
        try {
            auto activate = [snapshot, package] { return project(snapshot, package->descriptor()); };
            result.entries.push_back({activate(), std::move(activate)});
        } catch (const Rejected& e) { result.diagnostics.push_back(package->descriptor().id + ": " + e.what()); }
    }
    return result;
}

Projection activateWorkspaceSearchSkill(const ports::ToolDescription& literal)
{
    const auto tool = literalSearchDescriptor(literal);
    static const auto package = workspaceSearchSkill();
    ws::skill_registry registry;
    if (!registry.register_package(package)) throw Rejected("Could not register the built-in workspace search skill");
    return project(registry.snapshot(), package->descriptor(), tool);
}
}

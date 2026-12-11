#pragma once

#include <plugin_runtime/instance.hpp>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

namespace loom_ai::agent {

inline plugin_runtime::Result<QString> workflowDirectory(const std::string& entryConfig)
{
    namespace pr = plugin_runtime;
    using Result = pr::Result<QString>;
    const auto config = QJsonDocument::fromJson(QByteArray::fromStdString(entryConfig)).object();
    const auto configured = config.value(QStringLiteral("workflowDir"));
    auto directory = configured.toString();
    if (!configured.isUndefined() && (!configured.isString() || !QDir::isAbsolutePath(directory)))
        return Result::failure(pr::makeError(pr::ErrorCode::InvalidArgument, "workflowDir must be an absolute directory"));
    if (directory.isEmpty()) {
        const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!local.isEmpty()) directory = QDir(local).filePath(QStringLiteral("loom-ai-agent/workflows"));
    }
    if (directory.isEmpty())
        return Result::failure(pr::makeError(pr::ErrorCode::ConfigIo, "No Agent workflow directory"));
    return Result::success(std::move(directory));
}

} // namespace loom_ai::agent

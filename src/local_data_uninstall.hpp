#pragma once

#include <plugin_runtime/result.hpp>
#include <QStringList>

namespace loom_ai {
// Called only for a confirmed data purge after all Agent instances stop.
plugin_runtime::Result<void> deleteAgentLocalData(const QString& appData, const QStringList& configurations);
}

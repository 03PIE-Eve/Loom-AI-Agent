#pragma once

#include <loom_ai/workflow_template.hpp>
#include <optional>

namespace loom_ai::coverage_review {

inline constexpr char templateId[] = "requirements-coverage/v1";
inline constexpr char extractStage[] = "extract-requirements";
inline constexpr char reviewStage[] = "review-coverage";
inline constexpr char publishStage[] = "publish-report";

ports::WorkflowTemplateDefinition definition();
QVector<ports::WorkflowStageState> initialStages();
bool validFields(const QVector<ports::WorkflowTextField>& fields);
ports::WorkflowStagePrompt prompt(const ports::WorkflowRunRequest& request, const QString& stageId, int attempt,
                                  const QJsonObject& requirements);
std::optional<QJsonObject> validateRequirements(const ports::WorkflowRunRequest& request, const QJsonObject& response);
bool validCommittedRequirements(const ports::WorkflowRunRequest& request, const QJsonObject& requirements);
std::optional<QJsonObject> validateCoverage(const ports::WorkflowRunRequest& request, const QJsonObject& requirements,
                                            const QJsonObject& response);
QString renderReport(const QJsonObject& requirements, const QJsonObject& coverage);

} // namespace loom_ai::coverage_review

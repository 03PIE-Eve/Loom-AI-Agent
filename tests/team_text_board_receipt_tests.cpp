#include "team_text_receipt.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <future>
#include <iostream>

namespace {

namespace dg = loom_ai::delegation;
namespace disk = dg::receipt_detail;
namespace board = loom_ai::team_text;
using namespace loom_ai::ports;
using Role = TeamTextRole;
using Status = TeamTextRoleStatus;
using Error = TeamTextRoleError;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__func__) + ':' + std::to_string(__LINE__) + ": " #condition); } while (false)

const QString generation = QStringLiteral("7d314178-2570-4489-ad14-3ddfa18123d4");
const QString staleGeneration = QStringLiteral("416c2d32-865f-4cba-b15d-0e2eec77fd6a");
const QString summary = QStringLiteral("Only the LLM owns this exact result text. ");

TeamTextIdentity identity(const QString& run, const QString& workspace = QStringLiteral("board-workspace"))
{
    TeamTextIdentity value{{"board-history", "board-conversation", workspace, "board-task", run},
        "review-and-summary/v1", skillPresetId("loom.summary", "1.0.0", QString(64, 'a'), "fixed"),
        teamTextInputDigest("approved"), {}};
    value.modelBindingSha256 = teamTextModelBindingDigest(value, "vllm", "model", "http://127.0.0.1:8000/v1/chat/completions");
    CHECK(validTeamTextIdentity(value));
    return value;
}

board::Assignments assignments(const TeamTextIdentity& parent)
{
    return {{
        {{parent, Role::Reviewer, teamTextChildId(parent, Role::Reviewer)}, "reviewer", "text-review", generation},
        {{parent, Role::Summarizer, teamTextChildId(parent, Role::Summarizer)}, "summarizer", "text-summary", generation}
    }};
}

template<class Action> bool denied(dg::ReceiptErrorCode code, Action action)
{
    try {
        action();
    } catch (const dg::ReceiptError& error) {
        if (error.code != code) throw;
        return true;
    }
    return false;
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

void seed(const disk::ParentPaths& paths, const QByteArray& bytes)
{
    CHECK(QDir().mkpath(paths.marker()));
    QFile file(paths.receipt());
    CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush());
}

QString hash(const QJsonDocument& document)
{
    return QString::fromLatin1(QCryptographicHash::hash(document.toJson(QJsonDocument::Compact),
                                                        QCryptographicHash::Sha256).toHex());
}

QString outcome(const board::Assignment& item, const QString& status, const QString& error, const QString& text)
{
    const QJsonArray fields{"loom.ai.team-text-board-outcome/v3", teamTextRoleId(item.child.role), item.child.childId,
        item.memberId, item.capability, item.generation, status, error, text};
    return hash(QJsonDocument(fields));
}

void concurrentTransitions(const QString& directory)
{
    const auto parent = identity("parallel");
    const auto members = assignments(parent);
    const auto paths = disk::parentPaths(directory, parent.owner.runId);
    const auto& reviewer = members[0];
    const auto& summarizer = members[1];
    const TeamTextRoleResult completed{summarizer.child, Status::Completed, Error::None, summary};
    const TeamTextRoleResult failed{reviewer.child, Status::Failed, Error::ModelFailed, {}};
    {
        auto mixed = members;
        mixed[1].generation = staleGeneration;
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { dg::TeamTextReceipt receipt(directory, parent, mixed); }));
        mixed = members;
        mixed[1].capability = "text-review";
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { dg::TeamTextReceipt receipt(directory, parent, mixed); }));
        mixed = members;
        mixed[0].generation = mixed[1].generation = generation.toUpper();
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { dg::TeamTextReceipt receipt(directory, parent, mixed); }));
        CHECK(!QFile::exists(paths.marker()));

        dg::TeamTextReceipt receipt(directory, parent, members);
        const auto accepted = readFile(paths.receipt());
        CHECK(denied(dg::ReceiptErrorCode::Busy, [&] { dg::TeamTextReceipt::inspect(directory, parent); }));
        auto stale = summarizer;
        stale.generation = staleGeneration;
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.markStarted(stale); }));
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.settle(summarizer, completed); }));
        CHECK(readFile(paths.receipt()) == accepted);

        std::promise<void> gate;
        const auto ready = gate.get_future().share();
        const auto claim = [&] {
            ready.wait();
            return !denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.markStarted(reviewer); });
        };
        auto first = std::async(std::launch::async, claim);
        auto second = std::async(std::launch::async, claim);
        gate.set_value();
        CHECK(first.get() != second.get());

        receipt.markStarted(summarizer);
        const auto started = readFile(paths.receipt());
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.settle(stale, completed); }));
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.settle(reviewer, completed); }));
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] {
            receipt.settle(reviewer, {reviewer.child, Status::Failed, Error::None, {}});
        }));
        CHECK(readFile(paths.receipt()) == started);

        receipt.settle(summarizer, completed);
        const auto afterSummary = QJsonDocument::fromJson(readFile(paths.receipt())).object().value("children").toArray();
        CHECK(afterSummary.at(0).toObject().value("status") == QStringLiteral("started"));
        CHECK(afterSummary.at(1).toObject().value("status") == QStringLiteral("completed"));
        CHECK(denied(dg::ReceiptErrorCode::Invalid, [&] { receipt.settle(summarizer, completed); }));
        receipt.settle(reviewer, failed);
    }
    const auto saved = dg::TeamTextReceipt::inspect(directory, parent);
    CHECK(saved.has_value());
    CHECK(board::sameAssignment(saved->at(0).assignment, reviewer));
    CHECK(board::sameAssignment(saved->at(1).assignment, summarizer));
    CHECK(saved->at(0).status == dg::ReceiptStatus::Failed && saved->at(0).error == Error::ModelFailed);
    CHECK(saved->at(1).status == dg::ReceiptStatus::Completed && saved->at(1).error == Error::None);
    CHECK(saved->at(0).outcomeSha256 == outcome(reviewer, "failed", "model_failed", {}));
    CHECK(saved->at(1).outcomeSha256 == outcome(summarizer, "completed", "none", summary));
    const auto bytes = readFile(paths.receipt());
    CHECK(!bytes.contains(summary.trimmed().toUtf8()));
    CHECK(denied(dg::ReceiptErrorCode::Duplicate, [&] { dg::TeamTextReceipt receipt(directory, parent, members); }));
    CHECK(readFile(paths.receipt()) == bytes);
}

void coldRecovery(const QString& directory)
{
    const auto parent = identity("interrupted");
    const auto members = assignments(parent);
    const auto paths = disk::parentPaths(directory, parent.owner.runId);
    {
        dg::TeamTextReceipt receipt(directory, parent, members);
        receipt.markStarted(members[0]);
        receipt.markStarted(members[1]);
        receipt.settle(members[1], {members[1].child, Status::Completed, Error::None, summary});
    }
    const auto before = readFile(paths.receipt());
    const auto foreign = identity(parent.owner.runId, "foreign-workspace");
    CHECK(denied(dg::ReceiptErrorCode::Duplicate, [&] { dg::TeamTextReceipt::inspect(directory, foreign); }));
    CHECK(readFile(paths.receipt()) == before);
    const auto saved = dg::TeamTextReceipt::inspect(directory, parent);
    CHECK(saved.has_value());
    CHECK(saved->at(0).status == dg::ReceiptStatus::Interrupted && saved->at(0).outcomeSha256.isEmpty());
    CHECK(saved->at(1).status == dg::ReceiptStatus::Completed);
    CHECK(board::sameAssignment(saved->at(1).assignment, members[1]));
    CHECK(saved->at(1).outcomeSha256 == outcome(members[1], "completed", "none", summary));
    const auto repaired = readFile(paths.receipt());
    CHECK(repaired != before);
    CHECK(denied(dg::ReceiptErrorCode::Duplicate, [&] { dg::TeamTextReceipt receipt(directory, parent, members); }));
    CHECK(readFile(paths.receipt()) == repaired);

    // A checksummed but mixed generation is still outside the v3 format.
    auto mixed = QJsonDocument::fromJson(repaired).object();
    auto children = mixed.value("children").toArray();
    auto interrupted = children.at(0).toObject();
    interrupted.insert("generation", staleGeneration);
    children.replace(0, interrupted);
    mixed.insert("children", children);
    mixed.remove("sha256");
    mixed.insert("sha256", hash(QJsonDocument(mixed)));
    const auto malformed = QJsonDocument(mixed).toJson(QJsonDocument::Compact);
    seed(paths, malformed);
    CHECK(denied(dg::ReceiptErrorCode::Storage, [&] { dg::TeamTextReceipt::inspect(directory, parent); }));
    CHECK(readFile(paths.receipt()) == malformed);

    CHECK(QFile::remove(paths.receipt()));
    CHECK(denied(dg::ReceiptErrorCode::Storage, [&] { dg::TeamTextReceipt receipt(directory, parent, members); }));
    CHECK(!QFile::exists(paths.receipt()) && QFile::exists(paths.marker()));
}

void legacyReceipts(const QString& directory)
{
    const auto parent = identity("legacy-v2");
    const auto paths = disk::parentPaths(directory, parent.owner.runId);
    // Literal old wire bytes pin the schema and checksum independently of the new encoder.
    const QByteArray oldTerminal = R"golden({"children":[{"child":"b50c79008573d515ed0a0c294c773bbccd227b2d58bf55293037056d2416c3f7","role":"reviewer","status":"failed"},{"child":"d454be0d266b7dd459ea4b3800d02343725310efdf69d11c76f33118add049d7","role":"summarizer","status":"completed"}],"format":2,"identity":"c1f469ae0250afeab724ec1676b03b7149fcea10766d09b0d46ebf03ed41e64a","parent":"57509ede4703e06319f8d9ad938cd377ec1a28e506acd3588bf3d265cd50b07b","sha256":"4f7a6bbf3890cd7abf24e56e5003b16122f4355814aa43603ab82ae12a483021"})golden";
    seed(paths, oldTerminal);
    const auto terminal = dg::TeamTextReceipt::inspect(directory, parent);
    CHECK(terminal.has_value());
    CHECK(terminal->at(0).status == dg::ReceiptStatus::Failed && terminal->at(1).status == dg::ReceiptStatus::Completed);
    CHECK(terminal->at(1).assignment.generation.isEmpty() && terminal->at(1).outcomeSha256.isEmpty());
    CHECK(readFile(paths.receipt()) == oldTerminal);

    seed(paths, R"golden({"children":[{"child":"b50c79008573d515ed0a0c294c773bbccd227b2d58bf55293037056d2416c3f7","role":"reviewer","status":"started"},{"child":"d454be0d266b7dd459ea4b3800d02343725310efdf69d11c76f33118add049d7","role":"summarizer","status":"completed"}],"format":2,"identity":"c1f469ae0250afeab724ec1676b03b7149fcea10766d09b0d46ebf03ed41e64a","parent":"57509ede4703e06319f8d9ad938cd377ec1a28e506acd3588bf3d265cd50b07b","sha256":"4ff47fee4c22991519bfe254b4f6cd236e6b84f8ab82c4e9c2ea52567376a807"})golden");
    const auto recovered = dg::TeamTextReceipt::inspect(directory, parent);
    CHECK(recovered.has_value() && recovered->at(0).status == dg::ReceiptStatus::Interrupted);
    CHECK(recovered->at(1).status == dg::ReceiptStatus::Completed && recovered->at(1).outcomeSha256.isEmpty());
    const QByteArray expectedRepaired = R"golden({"children":[{"child":"b50c79008573d515ed0a0c294c773bbccd227b2d58bf55293037056d2416c3f7","role":"reviewer","status":"interrupted"},{"child":"d454be0d266b7dd459ea4b3800d02343725310efdf69d11c76f33118add049d7","role":"summarizer","status":"completed"}],"format":2,"identity":"c1f469ae0250afeab724ec1676b03b7149fcea10766d09b0d46ebf03ed41e64a","parent":"57509ede4703e06319f8d9ad938cd377ec1a28e506acd3588bf3d265cd50b07b","sha256":"84262099f54c67ea40b56ac6cdee838ec13b88413b8ade9d0d7f999c4752e2e7"})golden";
    CHECK(readFile(paths.receipt()) == expectedRepaired);
    CHECK(denied(dg::ReceiptErrorCode::Duplicate, [&] { dg::TeamTextReceipt receipt(directory, parent, assignments(parent)); }));
    CHECK(readFile(paths.receipt()) == expectedRepaired);

    const auto singleParent = identity("8bb622ce-4716-4aa9-9da0-71f990074f9a");
    const auto singlePaths = disk::parentPaths(directory, singleParent.owner.runId);
    const QByteArray oldSingle = R"golden({"child":"31ef3dbbee6d63b94e95abcb4a796f1a0c6b85bdbfb69992a8a35f396f982e08","format":1,"parent":"b9225e8593c8197b60aa2bc41a14fdd675f80ff7cd12bfccc53763662d325040","role":"reviewer","sha256":"65dbf83dfc3b84ec55e43fa7e88e709c2ae77dfced59f16e6ccfc043307284f3","status":"completed"})golden";
    seed(singlePaths, oldSingle);
    CHECK(denied(dg::ReceiptErrorCode::Duplicate, [&] { dg::TeamTextReceipt::inspect(directory, singleParent); }));
    CHECK(readFile(singlePaths.receipt()) == oldSingle);
}

} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir directory;
        CHECK(directory.isValid());
        concurrentTransitions(directory.path());
        coldRecovery(directory.path());
        legacyReceipts(directory.path());
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

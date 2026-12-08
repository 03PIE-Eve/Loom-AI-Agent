#include "material_workflow.hpp"
#include <QCoreApplication>
#include <QProcess>
#include <QTemporaryDir>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>

namespace {
namespace wf = loom_ai::workflow;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

const std::string snapshotHash(64, 'a');
const std::string resultHash(64, 'b');
const std::string privateAnswer = "synthetic private summary";
struct ConsentDenied {};

class Fixture {
public:
    explicit Fixture(fs::path root) : scope{root / "agent", "task", "first", "M", snapshotHash},
                                       receiptFile(root / "harness.receipt")
    {
        hooks.cancelled = [] { return false; };
        hooks.lookup = [&](const wf::Ticket& ticket) {
            std::ifstream f(receiptFile);
            std::string saved;
            std::getline(f, saved);
            if (saved != ticket.runId) return wf::Receipt{wf::Status::Absent};
            return wf::Receipt{status, scope.materialId, scope.snapshotSha256, result};
        };
        hooks.read = [&](const wf::Ticket& ticket) {
            CHECK(ticket.runId == scope.runId && ticket.actionId == "workflow-read");
            ++reads;
            std::ofstream f(receiptFile, std::ios::trunc);
            f << ticket.runId << '\n';
            f.close();
            CHECK(bool(f));
        };
        hooks.summarize = [&](const wf::Ticket& ticket) {
            CHECK(hooks.lookup(ticket).status == wf::Status::Completed);
            lastSource = ticket.runId;
            ++summaries;
            if (!consent) throw ConsentDenied{};
            return privateAnswer;
        };
    }
    wf::Scope scope;
    fs::path receiptFile;
    wf::Hooks hooks;
    wf::Status status = wf::Status::Completed;
    std::string result = resultHash;
    std::string lastSource;
    bool consent = true;
    int reads = 0, summaries = 0;
};

int crash(const QString& mode, const QString& path)
{
    Fixture fixture(path.toStdWString());
    auto read = fixture.hooks.read;
    fixture.hooks.read = [&](const wf::Ticket& ticket) {
        if (mode == "before") std::_Exit(81);
        read(ticket); // Receipt exists; Wuwe still considers the step running.
        std::_Exit(82);
    };
    wf::run(fixture.scope, fixture.hooks);
    return 1;
}

void restart(const QString& mode)
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {mode, temp.path()});
    CHECK(child.waitForFinished(15000));
    CHECK(child.exitCode() == (mode == "before" ? 81 : 82));
    Fixture next(temp.path().toStdWString());
    next.scope.runId = "second";
    CHECK(wf::run(next.scope, next.hooks) == privateAnswer);
    CHECK(next.reads == (mode == "before" ? 1 : 0));
    CHECK(next.lastSource == (mode == "before" ? "second" : "first"));
    CHECK(next.summaries == 1);
    for (const auto& entry : fs::directory_iterator(next.scope.directory)) {
        if (entry.path().extension() != ".json") continue;
        std::ifstream f(entry.path(), std::ios::binary);
        const std::string data{std::istreambuf_iterator<char>(f), {}};
        CHECK(data.find(privateAnswer) == std::string::npos);
        CHECK(data.find(resultHash) != std::string::npos);
    }

    // Even completed plans re-enter the current Run's LLM grant.
    next.scope.runId = "changed-grant";
    next.consent = false;
    try { wf::run(next.scope, next.hooks); throw std::runtime_error("missing consent failure"); }
    catch (const ConsentDenied&) {}
    CHECK(next.summaries == 2 && next.reads == (mode == "before" ? 1 : 0));

    next.consent = true;
    next.result = std::string(64, 'e');
    try { wf::run(next.scope, next.hooks); throw std::runtime_error("corrupted receipt accepted"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Interrupted); }
    CHECK(next.summaries == 2);
    next.scope.snapshotSha256[0] = 'f';
    try { wf::run(next.scope, next.hooks); throw std::runtime_error("changed material accepted"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Conflict); }
}

void unreconciled(wf::Status state, wf::Code error)
{
    QTemporaryDir temp;
    Fixture f(temp.path().toStdWString());
    f.status = state;
    for (const auto& run : {"first", "retry"}) {
        f.scope.runId = run;
        try { wf::run(f.scope, f.hooks); throw std::runtime_error("expected workflow refusal"); }
        catch (const wf::Error& e) { CHECK(e.code == error); }
    }
    CHECK(f.reads == 1 && f.summaries == 0);
    // The journal cannot turn a known action into a new, unissued action.
    fs::remove(f.receiptFile);
    f.scope.runId = "missing-record";
    try { wf::run(f.scope, f.hooks); throw std::runtime_error("lost receipt was treated as absent"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Interrupted); }
    CHECK(f.reads == 1 && f.summaries == 0);
}

void checkpointLoss()
{
    QTemporaryDir temp;
    Fixture f(temp.path().toStdWString());
    CHECK(wf::run(f.scope, f.hooks) == privateAnswer);
    fs::path checkpoint;
    for (const auto& entry : fs::directory_iterator(f.scope.directory))
        if (entry.path().extension() == ".json") checkpoint = entry.path();
    CHECK(!checkpoint.empty());
    std::string bytes;
    {
        std::ifstream in(checkpoint, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto key = bytes.find("\"run\":\"first\"");
    CHECK(key != std::string::npos);
    bytes.replace(key, 13, "\"run\":\"other\"");
    std::ofstream(checkpoint, std::ios::binary) << bytes; // Still valid JSON.
    f.scope.runId = "retry";
    try { wf::run(f.scope, f.hooks); throw std::runtime_error("modified record accepted"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Storage); }
    fs::remove(checkpoint);
    try { wf::run(f.scope, f.hooks); throw std::runtime_error("missing checkpoint accepted"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Interrupted); }
    CHECK(f.reads == 1 && f.summaries == 1);
}

void lockAndCancel()
{
    QTemporaryDir temp;
    Fixture f(temp.path().toStdWString());
    std::promise<void> entered, release;
    auto started = entered.get_future();
    auto wait = release.get_future();
    std::atomic<bool> stop{false};
    f.hooks.cancelled = [&] { return stop.load(); };
    const auto read = f.hooks.read;
    f.hooks.read = [&](const wf::Ticket& ticket) { entered.set_value(); wait.wait(); read(ticket); };
    auto running = std::async(std::launch::async, [&] { return wf::run(f.scope, f.hooks); });
    const auto reached = started.wait_for(3s);
    if (reached != std::future_status::ready) {
        release.set_value();
        running.get();
        throw std::runtime_error("workflow never entered the read step");
    }
    auto retry = f.scope;
    retry.runId = "second";
    bool conflict = false;
    try { wf::run(retry, f.hooks); } catch (const wf::Error& e) { conflict = e.code == wf::Code::Conflict; }
    stop.store(true);
    const auto pending = running.wait_for(10ms);
    release.set_value();
    CHECK(conflict && pending == std::future_status::timeout);
    try { running.get(); throw std::runtime_error("missing cancellation"); }
    catch (const wf::Error& e) { CHECK(e.code == wf::Code::Cancelled); }
    CHECK(f.summaries == 0 && f.reads == 1);
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        if (args.size() == 3) return crash(args[1], args[2]);
        restart("before");
        restart("after");
        unreconciled(wf::Status::Denied, wf::Code::Denied);
        unreconciled(wf::Status::Cancelled, wf::Code::Cancelled);
        unreconciled(wf::Status::Uncertain, wf::Code::Interrupted);
        checkpointLoss();
        lockAndCancel();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}

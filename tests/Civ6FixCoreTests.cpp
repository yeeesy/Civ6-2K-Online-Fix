#include "Civ6FixCore.h"
#include "FixSession.h"
#include "SessionStatusMailbox.h"
#include "SessionPresentation.h"
#include "FeedbackFile.h"
#include <chrono>
#include <fstream>
#include <iterator>
#include "SteamDiscovery.h"
#include "UpdateFlow.h"
#include "CompatibilityProbeTests.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>

namespace {

class TestRunner {
public:
    void Expect(bool condition, const std::string& name) {
        if (condition) {
            std::cout << "PASS: " << name << '\n';
        } else {
            std::cerr << "FAIL: " << name << '\n';
            ++failures_;
        }
    }

    int Finish() const {
        if (failures_ == 0) {
            std::cout << "ALL TESTS PASSED\n";
            return 0;
        }
        std::cerr << failures_ << " TEST(S) FAILED\n";
        return 1;
    }

private:
    int failures_ = 0;
};

std::uint64_t ReadImmediate64(const std::vector<std::uint8_t>& code,
                              std::size_t offset) {
    std::uint64_t value = 0;
    if (offset + sizeof(value) <= code.size()) {
        std::memcpy(&value, code.data() + offset, sizeof(value));
    }
    return value;
}

class ListenerOrderObserver final : public civ6fix::ISessionObserver {
public:
    explicit ListenerOrderObserver(std::vector<std::string>& order) : order_(order) {}

    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (status.phase == civ6fix::SessionPhase::Listening) {
            order_.push_back("listening");
        }
    }

private:
    std::vector<std::string>& order_;
};

class ListenerOrderPlatform final : public civ6fix::IFixSessionPlatform {
public:
    explicit ListenerOrderPlatform(std::vector<std::string>& order) : order_(order) {}

    civ6fix::PreparationResult Prepare() override {
        return {civ6fix::PreparationOutcome::Ready, L""};
    }

    bool LaunchViaSteam(std::wstring&) override {
        order_.push_back("launch");
        return true;
    }

    civ6fix::TargetScanResult ScanForTarget() override {
        return {civ6fix::TargetScanOutcome::Found,
                {42, targetProfile, L"scripted-target", 0, profileOwner}, 0};
    }

    civ6fix::RuntimeValidationResult ValidateRuntime(
        const civ6fix::TargetProcess&, const civ6fix::BuildProfile&) override {
        ++validationCalls;
        return {validationOutcome, validationError, L"scripted validation", validationProbe,
                std::nullopt, runtimeEvidence};
    }

    civ6fix::GuardInstallResult InstallGuard(
        const civ6fix::TargetProcess&, const civ6fix::BuildProfile&) override {
        ++installCalls;
        return {installOutcome, {0x1000, 0x2000, 0x3000, 0x3000, 0x4000},
                0, L"scripted install"};
    }

    civ6fix::TargetRunState QueryTargetState(
        const civ6fix::TargetProcess&) override {
        if (monitorReadsBeforeExit >= 0) {
            return monitorReadCalls >= monitorReadsBeforeExit
                       ? civ6fix::TargetRunState::Exited
                       : civ6fix::TargetRunState::Running;
        }
        return targetRunState;
    }

    civ6fix::MonitorSample ReadMonitorSample(
        const civ6fix::TargetProcess&, const civ6fix::InstalledGuard&) override {
        ++monitorReadCalls;
        if (!monitorSamples.empty()) {
            const auto index = (std::min)(
                static_cast<std::size_t>(monitorReadCalls - 1), monitorSamples.size() - 1);
            return monitorSamples[index];
        }
        return monitorSample;
    }

    civ6fix::HookCleanupOutcome RestoreOwnedHook(
        const civ6fix::TargetProcess&, const civ6fix::InstalledGuard&) override {
        ++restoreCalls;
        return cleanupOutcome;
    }

    std::uint64_t MonotonicMilliseconds() override { return now_++; }
    void SleepFor(std::uint32_t) override {}

    const civ6fix::BuildProfile* targetProfile = &civ6fix::kDx12Profile;
    std::shared_ptr<const civ6fix::BuildProfile> profileOwner;
    civ6fix::RuntimeValidationOutcome validationOutcome =
        civ6fix::RuntimeValidationOutcome::Valid;
    std::uint32_t validationError = 0;
    civ6fix::VectorProbeState validationProbe = civ6fix::VectorProbeState::NotAttempted;
    civ6fix::RuntimeEvidence runtimeEvidence;
    civ6fix::GuardInstallOutcome installOutcome =
        civ6fix::GuardInstallOutcome::FailedNoHook;
    civ6fix::TargetRunState targetRunState = civ6fix::TargetRunState::Exited;
    civ6fix::HookCleanupOutcome cleanupOutcome =
        civ6fix::HookCleanupOutcome::TargetExited;
    int validationCalls = 0;
    int installCalls = 0;
    int restoreCalls = 0;
    int monitorReadsBeforeExit = -1;
    int monitorReadCalls = 0;
    civ6fix::MonitorSample monitorSample;
    std::vector<civ6fix::MonitorSample> monitorSamples;

private:
    std::vector<std::string>& order_;
    std::uint64_t now_ = 0;
};

class SilentObserver final : public civ6fix::ISessionObserver {
public:
    void OnSessionStatus(const civ6fix::SessionStatus&) override {}
};

class CapturingObserver final : public civ6fix::ISessionObserver {
public:
    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        last = status;
    }
    civ6fix::SessionStatus last;
};

class MonitoringCountObserver final : public civ6fix::ISessionObserver {
public:
    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (status.phase == civ6fix::SessionPhase::Monitoring) {
            ++monitoringUpdates;
        }
    }

    int monitoringUpdates = 0;
};

class StopAtMonitoringObserver final : public civ6fix::ISessionObserver {
public:
    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (!stopped_ && status.phase == civ6fix::SessionPhase::Monitoring &&
            session != nullptr) {
            stopped_ = true;
            session->RequestStop();
        }
    }

    civ6fix::FixSession* session = nullptr;

private:
    bool stopped_ = false;
};

class ReviewStopObserver final : public civ6fix::ISessionObserver {
public:
    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (session != nullptr &&
            (stopBeforeInstall
                 ? status.phase == civ6fix::SessionPhase::InstallingGuard
                 : status.phase == civ6fix::SessionPhase::Monitoring &&
                       ((status.discoveryState == 4 && status.ssoState == 4) ||
                        (stopAfterSample && status.diagnostics.samples != 0)))) {
            session->RequestStop();
        }
    }
    civ6fix::FixSession* session = nullptr;
    bool stopBeforeInstall = false;
    bool stopAfterSample = false;
};

class LaunchAtListeningObserver final : public civ6fix::ISessionObserver {
public:
    explicit LaunchAtListeningObserver(std::vector<std::string>& order)
        : order_(order) {}

    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (!requested_ && status.phase == civ6fix::SessionPhase::Listening &&
            session != nullptr) {
            order_.push_back("listening");
            requested_ = true;
            session->RequestSteamLaunch();
        }
    }

    civ6fix::FixSession* session = nullptr;

private:
    std::vector<std::string>& order_;
    bool requested_ = false;
};

class CancelLaunchObserver final : public civ6fix::ISessionObserver {
public:
    civ6fix::FixSession* session = nullptr;
    void OnSessionStatus(const civ6fix::SessionStatus& status) override {
        if (status.phase == civ6fix::SessionPhase::Listening) session->RequestStop();
    }
};

void TestFailureBoundaries(TestRunner& tests) {
    using namespace civ6fix;
    const std::array<std::uint8_t,6> direct={0xff,0x15,0x20,0,0,0};
    auto wrong=direct;wrong[1]=0x25;
    tests.Expect(MatchesIndirectUnlockCall(direct,0x1000,0x1020) &&
                 !MatchesIndirectUnlockCall(wrong,0x1000,0x1020) &&
                 !MatchesIndirectUnlockCall(direct,0x1000,0x1010),
                 "the new build must return immediately from a call to the verified unlock IAT slot");
    std::vector<std::string> order;
    ListenerOrderPlatform platform(order);
    CancelLaunchObserver cancel;
    SessionOptions options;
    options.launchViaSteam = true;
    FixSession session(platform, cancel, options);
    cancel.session = &session;
    tests.Expect(session.Run() == SessionResult::CancelledBeforeWrite && order.empty(),
                 "cancel at listening prevents a pending Steam launch");
    ListenerOrderPlatform stopped(order);
    stopped.installOutcome = GuardInstallOutcome::Installed;
    stopped.cleanupOutcome = HookCleanupOutcome::UnreadableNoWrite;
    StopAtMonitoringObserver observer;
    FixSession monitor(stopped, observer);
    observer.session = &monitor;
    tests.Expect(monitor.Run() != SessionResult::CancelledHookNotOwnedNoWrite && stopped.restoreCalls == 1,
                 "unreadable ownership is not evidence of a foreign hook");
    tests.Expect(!CanFreeGuardAfterFailedPublish({true,false,true,true,false,true},0x1000,0x1000),
                 "an attempted IAT write with uncertain history never hot-frees the guard");
    ListenerOrderPlatform changing(order);
    changing.installOutcome = GuardInstallOutcome::Installed;
    changing.monitorReadsBeforeExit = 81;
    for (int i=0; i<81; ++i) changing.monitorSamples.emplace_back(true,0,2+(i%2),2);
    CapturingObserver history;
    FixSession trace(changing,history);
    trace.Run();
    tests.Expect(history.last.diagnostics.events.size()==81 && history.last.diagnostics.omittedEvents==0,
                 "final feedback preserves every observed transition beyond the live display limit");
    const auto tmp = std::filesystem::temp_directory_path() /
        ("civ6-feedback-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(tmp)) {tests.Expect(false,"exclusive feedback fixture");return;}
    history.last.detail=L"PRIVATE-LOCAL-DETAIL";
    const auto first = SaveFeedbackFile(tmp/"feedback",L"1.2.0-rc.1",history.last,false);
    const auto second = SaveFeedbackFile(tmp/"feedback",L"1.2.0-rc.1",history.last,false);
    std::ifstream file(second,std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)),{});
    file.close();
    tests.Expect(!first.empty() && second!=first && second.extension()==L".txt" &&
        bytes.rfind("\xEF\xBB\xBF",0)==0 && bytes.find("PRIVATE-LOCAL-DETAIL")==std::string::npos &&
        bytes.find("TargetExited")!=std::string::npos &&
        LastFeedbackFile(tmp/"feedback")==second,
        "a complete private-safe UTF-8 report can be retrieved on a later run without overwriting another");
    tests.Expect(SaveFeedbackFile(tmp/"feedback",L"../bad",history.last,false).empty() &&
                 SaveFeedbackFile(tmp/"feedback",L"1.2.0",SessionStatus{},false).empty(),
                 "report export rejects unsafe filenames and unfinished terminal evidence");
    std::error_code ec;
    if (!first.empty()) std::filesystem::remove(first,ec);
    if (!second.empty()) std::filesystem::remove(second,ec);
    std::filesystem::remove(tmp/"feedback",ec); std::filesystem::remove(tmp,ec);
}

void TestUpdateStartup(TestRunner& tests) {
    namespace fs=std::filesystem;
    const auto tmp=fs::temp_directory_path() /
        ("civ6-startup-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if(!fs::create_directory(tmp)){tests.Expect(false,"exclusive update fixture");return;}
    const auto pending=tmp/(".civ6-update-"+std::string(32,'a'));
    const auto unrelated=tmp/".civ6-update-notes";
    fs::create_directory(unrelated);
    {std::ofstream file(pending);file<<"notes";}
    tests.Expect(!civ6fix::HasPendingTransaction(tmp),"unrelated folders and exact-name ordinary files do not trigger GUI recovery");
    fs::remove(pending);fs::create_directory(pending);
    tests.Expect(civ6fix::HasPendingTransaction(tmp),"a real transaction directory blocks unattended startup");
    fs::remove(pending);fs::remove(unrelated);fs::remove(tmp);
}

void TestDetailedDiagnostics(TestRunner& tests) {
    using namespace civ6fix;
    tests.Expect(std::wstring(ClipboardFeedback(false)) == L"复制失败" &&
                     std::wstring(ClipboardFeedback(true)) == L"已复制",
                 "clipboard failure is not presented as a successful diagnostic copy");
    for (const bool apiSuccess : {false, true}) {
        std::uint64_t output = 123;
        const auto error = ReadExactValue([&](std::uintptr_t, void* destination, std::size_t) {
            std::memset(destination, 0xFF, 2);
            return RawReadResult{apiSuccess, 2, apiSuccess ? 0U : 5U};
        }, 0x1000, output);
        tests.Expect(output == 123 && error == (apiSuccess ? 299U : 5U),
                     apiSuccess ? "short successful reads cannot leak partial values"
                                : "failed reads cannot modify a trusted output");
    }
    int calls = 0;
    int output = -1;
    const auto overflowError = ReadExactValue([&](std::uintptr_t, void*, std::size_t) {
        ++calls; return RawReadResult{true, sizeof(int), 0};
    }, (std::numeric_limits<std::uintptr_t>::max)(), output);
    tests.Expect(overflowError == 487 && calls == 0 && output == -1,
                 "exact reads reject range overflow before invoking the reader");

    for (int failurePosition = 0; failurePosition < 2; ++failurePosition) {
        int reads = 0;
        const auto probe = ReadLockVector([&](std::uintptr_t, auto& value) -> std::uint32_t {
            value = 0;
            return reads++ == failurePosition ? 299U : 0U;
        }, 0x1000, 2);
        tests.Expect(probe.state == VectorProbeState::ReadFailed && probe.error == 299,
                     failurePosition == 0 ? "unreadable vector begin is not treated as uninitialized"
                                          : "unreadable vector end is not treated as uninitialized");
    }
    const auto emptyVector = ReadLockVector([](std::uintptr_t, auto& value) -> std::uint32_t {
        value = 0; return 0;
    }, 0x1000, 2);
    tests.Expect(emptyVector.state == VectorProbeState::NotCreated,
                 "only a successfully read zero-zero vector may skip the optional mutex probe");
    const auto malformedVector = ReadLockVector([](std::uintptr_t address, auto& value) -> std::uint32_t {
        value = address == 0x1000 ? 0x2000 : 0;
        return 0;
    }, 0x1000, 2);
    tests.Expect(malformedVector.state == VectorProbeState::InvalidLayout,
                 "a partially initialized nonempty lock vector fails closed");

    const auto missing = ReadServiceField([](std::uintptr_t, auto& value) -> std::uint32_t {
        value = 0; return 0;
    }, 0x1000, 0x88, output);
    tests.Expect(missing.quality == ReadQuality::NotCreated && output == -1,
                 "a null service pointer is distinguished from a read error");
    const auto failedPointer = ReadServiceField([](std::uintptr_t, auto& value) -> std::uint32_t {
        value = 4; return 5;
    }, 0x1000, 0x88, output);
    tests.Expect(failedPointer.quality == ReadQuality::PointerReadFailed &&
                     failedPointer.error == 5 && output == -1,
                 "failed pointer reads cannot manufacture a ready state");
    const auto failedState = ReadServiceField([](std::uintptr_t address, auto& value) -> std::uint32_t {
        value = address == 0x1000 ? 0x2000 : 4;
        return address == 0x1000 ? 0U : 299U;
    }, 0x1000, 0x88, output);
    tests.Expect(failedState.quality == ReadQuality::ValueReadFailed && output == -1,
                 "partial service state reads discard even a ready-looking value");
    const auto invalidPointer = ReadServiceField([](std::uintptr_t, auto& value) -> std::uint32_t {
        using Value = std::remove_reference_t<decltype(value)>;
        value = (std::numeric_limits<Value>::max)(); return 0;
    }, 0x1000, 0x88, output);
    tests.Expect(invalidPointer.quality == ReadQuality::InvalidAddress && output == -1,
                 "service state offset cannot overflow the address space");
    const auto counterFailure = SampleMonitor([](std::uintptr_t address, auto& value) -> std::uint32_t {
        value = address == 0x2000 || address == 0x3000 ? 0x4000 : 4;
        return address == 0x1000 ? 299U : 0U;
    }, 0x1000, 0x2000, 0x3000);
    tests.Expect(!counterFailure.readable && counterFailure.skippedInvalidUnlocks == 0 &&
                     counterFailure.counter.error == 299 && counterFailure.discoveryState == 4 &&
                     counterFailure.ssoState == 4,
                 "counter failure does not suppress independent service readings");
    int candidateReads = 0;
    const auto observation = SampleCandidateServices([&](std::uintptr_t address, auto& value) -> std::uint32_t {
        ++candidateReads;
        value = address == 0x2000 || address == 0x3000 ? 0x4000 : 4;
        return 0;
    }, 0x2000, 0x3000);
    tests.Expect(candidateReads == 4 && observation.counter.quality == ReadQuality::NotSampled &&
                     observation.discoveryState == 4 && observation.ssoState == 4 && !CompleteSample(observation),
                 "read-only observations never read or invent an installed guard counter");
    {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        platform.installOutcome = GuardInstallOutcome::Installed;
        platform.targetRunState = TargetRunState::Running;
        platform.monitorSample = counterFailure;
        CapturingObserver observer;
        SessionOptions options;
        options.monitorTimeoutMs = 15;
        FixSession session(platform, observer, options);
        tests.Expect(session.Run() == SessionResult::MonitorTimedOutHookKept &&
                         observer.last.diagnostics.completeSamples == 0 && platform.restoreCalls == 0,
                     "ready service values with an unreadable counter are not reported as success");
    }
    SessionDiagnostics history;
    history.available = true;
    for (std::uint64_t i = 0; i < 100; ++i) history.Record({true, i, 2, 2}, i * 10);
    tests.Expect(history.eventCount == 32 && history.events.size() == 32 && history.omittedEvents == 68 &&
                     history.events[3].atMs == 30 && history.events[4].atMs == 720 && history.events.back().atMs == 990,
                 "bounded timeline retains first four and latest twenty-eight changes");
    tests.Expect(history.samples == 100 && history.completeSamples == 100 && history.maxSampleGapMs == 10 &&
                     history.firstInterceptionAtMs == std::optional<std::uint64_t>(10),
                 "timeline aggregates retain accurate totals gaps and first intervention time");
    const auto eventCount = history.eventCount;
    history.Record({true, 99, 2, 2}, 1010);
    tests.Expect(history.eventCount == eventCount && history.samples == 101 && history.omittedEvents == 68,
                 "identical polls increase totals without duplicating timeline entries");
    history.Record(counterFailure, 1020);
    tests.Expect(history.counter.failures == 1 && history.counter.lastError == 299 &&
                     history.lastGoodCounter == 99 && history.lastGoodDiscovery == 4 &&
                     history.counter.lastValueAtMs == 1010,
                 "last good value and freshness remain distinct from failed latest read");

    SessionStatus status;
    status.phase = SessionPhase::Completed;
    status.result = SessionResult::MonitorTimedOutHookKept;
    status.profile = &kDx12Profile;
    status.diagnostics = history;
    const auto report = BuildShareableDiagnostic(L"fixture", status, false);
    tests.Expect(report.find(L"T1-COUNTER-UNREADABLE") != std::wstring::npos &&
                     report.find(L"最近有效=99") != std::wstring::npos &&
                     report.find(L"省略中间") != std::wstring::npos && report.size() < 20000,
                 "diagnostic includes bounded timeline category and explicit last-good evidence");
    const wchar_t* expectedCategories[] = {L"T0-NO-SAMPLE", L"T1-COUNTER-UNREADABLE",
        L"T2-STATE-UNREADABLE", L"T3-OBJECT-NOT-CREATED", L"T4-INTERCEPTED-NOT-READY",
        L"T5-NO-INTERCEPTION-NOT-READY"};
    bool categoriesMatch = true;
    for (int category = 0; category < 6; ++category) {
        status.diagnostics = {};
        status.diagnostics.available = true;
        MonitorSample sample(true, category == 4 ? 1U : 0U, 2, 2);
        if (category == 1) sample.counter = {ReadQuality::ValueReadFailed, 299};
        if (category == 2) sample.discovery = {ReadQuality::PointerReadFailed, 5};
        if (category == 3) sample.sso = {ReadQuality::NotCreated, 0};
        if (category != 0) status.diagnostics.Record(sample, 10);
        const auto categorized = BuildShareableDiagnostic(L"fixture", status, false);
        categoriesMatch &= categorized.find(expectedCategories[category]) != std::wstring::npos;
    }
    tests.Expect(categoriesMatch, "all six timeout categories distinguish observation failures from unready states");
    BuildProfile hostileProfile = kDx12Profile;
    hostileProfile.id = L"SECRET_ACCOUNT";
    hostileProfile.executableName = L"S:\\PrivateOwner\\private.exe";
    hostileProfile.sha256 = L"SECRET_HASH";
    status.profile = &hostileProfile;
    status.pid = 987654321;
    status.detail = L"S:\\PrivateOwner\\raw.jsonl 0xDEADBEEF token=SECRET_ACCOUNT";
    bool privacySafe = true;
    for (int result = 0; result <= static_cast<int>(SessionResult::UnsupportedAfterProbeCleanupUncertain); ++result) {
        status.result = static_cast<SessionResult>(result);
        const auto shared = BuildShareableDiagnostic(L"fixture", status, true);
        for (const auto* secret : {L"PrivateOwner", L"raw.jsonl", L"0xDEADBEEF", L"SECRET_ACCOUNT", L"SECRET_HASH", L"987654321"})
            privacySafe &= shared.find(secret) == std::wstring::npos;
    }
    tests.Expect(privacySafe, "every result branch excludes raw detail profile strings path PID address and secrets");
    {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        platform.installOutcome = GuardInstallOutcome::Installed;
        platform.targetRunState = TargetRunState::Running;
        platform.cleanupOutcome = HookCleanupOutcome::RestoreOwnedAndRetainAllocation;
        platform.monitorSample = {true, 0, 2, 2};
        ReviewStopObserver observer;
        observer.stopAfterSample = true;
        SessionOptions options;
        options.monitorTimeoutMs = 0;
        FixSession session(platform, observer, options);
        observer.session = &session;
        tests.Expect(session.Run() == SessionResult::CancelledOwnedHookRestoredAllocationRetained &&
                         platform.restoreCalls == 1,
                     "cancel during an unready sample wins over an already expired deadline");
    }
}

}  // namespace

void TestSessionReview(TestRunner& tests) {

    for (const bool beforeInstall : {false, true}) {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        platform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
        platform.targetRunState = civ6fix::TargetRunState::Running;
        platform.monitorSample = {true, 1, 4, 4};
        platform.cleanupOutcome =
            civ6fix::HookCleanupOutcome::RestoreOwnedAndRetainAllocation;
        ReviewStopObserver observer;
        observer.stopBeforeInstall = beforeInstall;
        civ6fix::FixSession session(platform, observer);
        observer.session = &session;
        const auto result = session.Run();
        tests.Expect(beforeInstall
                         ? result == civ6fix::SessionResult::CancelledBeforeWrite &&
                               platform.installCalls == 0
                         : result == civ6fix::SessionResult::CancelledOwnedHookRestoredAllocationRetained &&
                               platform.restoreCalls == 1,
                     beforeInstall ? "cancel at install boundary prevents publication"
                                   : "cancel during ready sample wins over success");
    }
    tests.Expect(
        civ6fix::DecideMonitoring({0, 5, 4, false, false}) ==
                civ6fix::MonitorDecision::ContinueMonitoring &&
            civ6fix::DecideMonitoring({1, 4, (std::numeric_limits<int>::max)(), false, false}) ==
                civ6fix::MonitorDecision::ContinueMonitoring,
        "unrecognized service states cannot be reported as online");

    std::vector<std::string> diagnosticOrder;
    ListenerOrderPlatform diagnosticPlatform(diagnosticOrder);
    diagnosticPlatform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
    diagnosticPlatform.targetRunState = civ6fix::TargetRunState::Running;
    diagnosticPlatform.monitorSamples = {{true, 0, 2, 2}, {false, 0, -1, -1}};
    CapturingObserver diagnosticObserver;
    civ6fix::SessionOptions diagnosticOptions;
    diagnosticOptions.monitorTimeoutMs = 10;
    civ6fix::FixSession diagnosticSession(diagnosticPlatform, diagnosticObserver,
                                         diagnosticOptions);
    const auto diagnosticResult = diagnosticSession.Run();
    const auto failedReadReport = civ6fix::BuildShareableDiagnostic(
        L"test-build", diagnosticObserver.last, false);
    tests.Expect(diagnosticResult == civ6fix::SessionResult::MonitorTimedOutHookKept &&
                     diagnosticObserver.last.discoveryState == -1 &&
                     diagnosticObserver.last.ssoState == -1 &&
                     diagnosticPlatform.restoreCalls == 0,
                 "failed final reads do not present stale values as current or remove guard");
    tests.Expect(failedReadReport.find(L"诊断格式：3") != std::wstring::npos &&
                     failedReadReport.find(L"读取失败") != std::wstring::npos &&
                     failedReadReport.find(L"时间线") != std::wstring::npos &&
                     failedReadReport.find(L"毫秒") != std::wstring::npos,
                 "timeout diagnostic carries read quality and relative event evidence");

}

void TestDiscoveryAndPresentation(TestRunner& tests) {
    const auto steamLibraries = civ6fix::ParseSteamLibraryFolders(
        R"VDF("libraryfolders"
{
    "0" { "path" "C:\\Program Files (x86)\\Steam" }
    "1" { "path" "T:\\SteamLibrary" }
})VDF");
    tests.Expect(steamLibraries.size() == 2 &&
                     steamLibraries[1] == L"T:\\SteamLibrary",
                 "modern Steam libraryfolders VDF yields portable library paths");

    tests.Expect(
        civ6fix::ParseSteamLibraryFolders(
            std::string(civ6fix::kMaxSteamMetadataBytes + 1, 'x'))
            .empty(),
        "oversized Steam metadata is rejected before token expansion");

    std::string excessiveLibraries = "\"libraryfolders\" {";
    for (std::size_t index = 0;
         index < civ6fix::kMaxSteamLibraryCount + 1; ++index) {
        excessiveLibraries += "\"" + std::to_string(index) +
                              "\" { \"path\" \"C:\\\\Steam" +
                              std::to_string(index) + "\" }";
    }
    excessiveLibraries += "}";
    tests.Expect(
        civ6fix::ParseSteamLibraryFolders(excessiveLibraries).size() ==
            civ6fix::kMaxSteamLibraryCount,
        "Steam library discovery has a fixed path-count budget");
    tests.Expect(
        civ6fix::ParseSteamLibraryFolders(
            R"VDF("libraryfolders" { "0" { "path" "\\\\server\\Steam" } })VDF")
            .empty(),
        "direct UNC Steam libraries are rejected to avoid unbounded network probes");
    tests.Expect(
        civ6fix::ParseSteamAppInstallDir(
            R"VDF("AppState" { "appid" "289070" "installdir" "Sid Meier's Civilization VI" })VDF") ==
            std::optional<std::wstring>(L"Sid Meier's Civilization VI"),
        "Steam manifest binds installdir to the Civilization VI app id");
    tests.Expect(
        !civ6fix::ParseSteamAppInstallDir(
             R"VDF("AppState" { "appid" "123" "installdir" "Sid Meier's Civilization VI" })VDF")
             .has_value(),
        "a mismatched Steam app manifest cannot select a game directory");

    civ6fix::SessionStatusMailbox mailbox;
    tests.Expect(!mailbox.TryPop().has_value(),
                 "unsolicited UI wake-up is harmless when the mailbox is empty");
    civ6fix::SessionStatus firstStatus;
    firstStatus.detail = L"first";
    civ6fix::SessionStatus secondStatus;
    secondStatus.detail = L"second";
    mailbox.Push(firstStatus);
    mailbox.Push(secondStatus);
    const auto poppedFirst = mailbox.TryPop();
    const auto poppedSecond = mailbox.TryPop();
    tests.Expect(poppedFirst.has_value() && poppedSecond.has_value() &&
                     poppedFirst->detail == L"first" &&
                     poppedSecond->detail == L"second" &&
                     !mailbox.TryPop().has_value(),
                 "worker statuses remain owned in-process and drain in FIFO order");

    const auto candidatePresentation = civ6fix::PresentSessionResult(
        civ6fix::SessionResult::CandidateDetectedReadOnly);
    tests.Expect(candidatePresentation.detail.find(L"未写入") !=
                     std::wstring::npos,
                 "a read-only candidate result explicitly says the process was not modified");

    civ6fix::SessionStatus fixedStatus;
    fixedStatus.phase = civ6fix::SessionPhase::Completed;
    fixedStatus.result = civ6fix::SessionResult::Fixed;
    const auto fixedControls = civ6fix::PresentSessionControls(fixedStatus);
    const auto fixedPresentation =
        civ6fix::PresentSessionStatus(fixedStatus);
    tests.Expect(
        fixedControls.primaryAction ==
                civ6fix::SessionPrimaryAction::CloseWindow &&
            fixedControls.primaryLabel == L"关闭窗口" &&
            fixedControls.primaryEnabled,
        "a completed repair offers an enabled Close Window action");
    tests.Expect(
        fixedPresentation.detail.find(L"现在可以关闭窗口") !=
                std::wstring::npos &&
            fixedPresentation.detail.find(L"游戏退出时") !=
                std::wstring::npos,
        "repair success explains that the window may close before the game exits");

    fixedStatus.pid = 42;
    fixedStatus.profile = &civ6fix::kVerifiedDx11Profile;
    fixedStatus.skippedInvalidUnlocks = 1;
    fixedStatus.discoveryState = 4;
    fixedStatus.ssoState = 4;
    fixedStatus.detail =
        L"R:\\PrivateProfile\\ExampleUser\\private.jsonl at 0x12345678";
    const std::wstring shareableDiagnostic =
        civ6fix::BuildShareableDiagnostic(L"9.8.7-test", fixedStatus, false);
    tests.Expect(
        shareableDiagnostic.find(L"9.8.7-test") != std::wstring::npos &&
            shareableDiagnostic.find(L"DirectX 11") != std::wstring::npos &&
            shareableDiagnostic.find(L"Verified") != std::wstring::npos &&
            shareableDiagnostic.find(L"Discovery：4") != std::wstring::npos &&
            shareableDiagnostic.find(L"SSO：4") != std::wstring::npos &&
            shareableDiagnostic.find(L"PID：42") == std::wstring::npos &&
            shareableDiagnostic.find(L"ExampleUser") == std::wstring::npos &&
            shareableDiagnostic.find(L"private.jsonl") == std::wstring::npos &&
            shareableDiagnostic.find(L"0x12345678") == std::wstring::npos &&
            shareableDiagnostic.find(L"日志路径、PID 和内存地址") !=
                std::wstring::npos,
        "the copied diagnostic is shareable without local paths, PID, addresses, or raw platform detail");

    const auto naturalOnlinePresentation = civ6fix::PresentSessionResult(
        civ6fix::SessionResult::OnlineWithoutIntervention);
    tests.Expect(
        naturalOnlinePresentation.detail.find(L"现在可以关闭窗口") !=
            std::wstring::npos,
        "natural online success offers the same unambiguous close guidance");

    const auto exitedPresentation = civ6fix::PresentSessionResult(
        civ6fix::SessionResult::TargetExited);
    tests.Expect(
        exitedPresentation.detail.find(L"关闭窗口") != std::wstring::npos,
        "a finished game explicitly tells the user how to close the helper");
    tests.Expect(
        civ6fix::ExitCodeForSessionResult(civ6fix::SessionResult::TargetExited) !=
            0,
        "headless mode does not report a pre-result target exit as success");

    civ6fix::SessionStatus monitoringStatus;
    monitoringStatus.phase = civ6fix::SessionPhase::Monitoring;
    const auto monitoringControls =
        civ6fix::PresentSessionControls(monitoringStatus);
    tests.Expect(
        monitoringControls.primaryAction ==
                civ6fix::SessionPrimaryAction::RequestStop &&
            monitoringControls.primaryLabel == L"停止并撤销保护" &&
            monitoringControls.primaryEnabled,
        "an installed guard offers an explicit stop-and-restore action");

    civ6fix::SessionStatus waitingStatus;
    waitingStatus.phase = civ6fix::SessionPhase::WaitingForGame;
    const auto waitingControls = civ6fix::PresentSessionControls(waitingStatus);
    const auto waitingLaunchControl =
        civ6fix::PresentSessionLaunchControl(waitingStatus, false);
    const auto waitingPresentation =
        civ6fix::PresentSessionStatus(waitingStatus);
    tests.Expect(
        waitingControls.primaryAction ==
                civ6fix::SessionPrimaryAction::RequestStop &&
            waitingControls.primaryLabel == L"取消本次" &&
            waitingControls.primaryEnabled,
        "a pre-write session offers a clear cancellation action");
    tests.Expect(
        waitingLaunchControl.visible && waitingLaunchControl.enabled &&
            waitingLaunchControl.action ==
                civ6fix::SessionLaunchAction::RequestSteamDefault &&
            waitingLaunchControl.label.find(L"默认项") != std::wstring::npos &&
            waitingPresentation.detail.find(L"手动") != std::wstring::npos &&
            waitingPresentation.detail.find(L"不保证") != std::wstring::npos,
        "the waiting GUI recommends manual renderer choice and labels the explicit Steam default action truthfully");
    const auto requestedLaunchControl =
        civ6fix::PresentSessionLaunchControl(waitingStatus, true);
    tests.Expect(
        requestedLaunchControl.visible && !requestedLaunchControl.enabled &&
            requestedLaunchControl.action ==
                civ6fix::SessionLaunchAction::None &&
            requestedLaunchControl.label.find(L"已请求") != std::wstring::npos,
        "the Steam default action disables immediately after one request");

    civ6fix::SessionStatus retryStatus;
    retryStatus.phase = civ6fix::SessionPhase::Completed;
    retryStatus.result = civ6fix::SessionResult::ExistingGameNoWrite;
    const auto retryLaunchControl =
        civ6fix::PresentSessionLaunchControl(retryStatus, false);
    tests.Expect(
        retryLaunchControl.visible && retryLaunchControl.enabled &&
            retryLaunchControl.action ==
                civ6fix::SessionLaunchAction::RetrySession &&
            retryLaunchControl.label == L"重新检测",
        "the shared secondary button becomes Retry only for retryable terminal results");

}

void TestAutomaticCompatibility(TestRunner& tests) {
    compatibility_test::Run(tests);
    {
        using namespace civ6fix;
        for (int scenario=0;scenario<5;++scenario) {
            std::vector<std::string> order;
            ListenerOrderPlatform platform(order);
            CapturingObserver observer;
            auto profile = std::make_shared<BuildProfile>(kDx12Profile);
            profile->supportState = SupportState::CompatibleProbe;
            platform.profileOwner=profile;
            platform.targetProfile=profile.get();
            platform.targetRunState=TargetRunState::Running;
            platform.installOutcome=GuardInstallOutcome::Installed;
            platform.cleanupOutcome=HookCleanupOutcome::RestoreOwnedAndRetainAllocation;
            MonitorSample early{true,0,2,2};
            if (scenario==0) early.counter={ReadQuality::ValueReadFailed,299};
            if (scenario==1) early.discovery={ReadQuality::PointerReadFailed,299};
            if (scenario==2) early.sso={ReadQuality::ValueReadFailed,299};
            if (scenario==3) early.skippedInvalidUnlocks=1;
            if (scenario==4) early.discovery={ReadQuality::NotCreated,0};
            platform.monitorSamples.assign(32,early);
            platform.monitorSamples.emplace_back(true,0,2,2);
            SessionOptions options; options.monitorTimeoutMs=100;
            FixSession session(platform,observer,options);
            const auto result=session.Run();
            tests.Expect(observer.last.diagnostics.samples==33 &&
                         (scenario==4 ? result==SessionResult::UnsupportedAfterProbeRestored && platform.restoreCalls==1
                                      : result==SessionResult::MonitorTimedOutHookKept && platform.restoreCalls==0),
                         "probe timeout preserves prior read errors and interventions but permits early absent objects");
        }
        SessionStatus status;
        status.phase=SessionPhase::Completed;
        status.result=SessionResult::MonitorTimedOutHookKept;
        status.diagnostics.available=true;
        status.diagnostics.guardInstalled=true;
        status.diagnostics.finalOwnership=IatOwnership::ForeignOwner;
        const auto report=BuildShareableDiagnostic(L"test",status,false);
        tests.Expect(report.find(L"指向其他目标")!=report.npos && report.find(L"Hook Guard 保留到游戏退出")==report.npos,
                     "timeout feedback distinguishes entry ownership from retained allocation");
        for (const bool cancel : {false,true}) {
            std::vector<std::string> order;
            ListenerOrderPlatform platform(order);
            CapturingObserver observer;
            SessionOptions options; options.launchViaSteam=true;
            FixSession session(platform,observer,options);
            if(cancel)session.RequestStopBeforeWrite();
            session.Run();
            const auto text=BuildShareableDiagnostic(L"test",observer.last,true);
            tests.Expect(order.empty()==cancel && (text.find(L"已请求 Steam 默认项")==text.npos)==cancel,
                         "feedback reports an actual launch request only after the platform call");
        }
    }
    {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        CapturingObserver observer;
        auto owned = std::make_shared<civ6fix::BuildProfile>(civ6fix::kDx12Profile);
        owned->supportState = civ6fix::SupportState::CompatibleProbe;
        platform.profileOwner = owned;
        platform.targetProfile = owned.get();
        platform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
        platform.targetRunState = civ6fix::TargetRunState::Running;
        platform.monitorSample = {true, 0, 2, 2};
        platform.cleanupOutcome = civ6fix::HookCleanupOutcome::RestoreOwnedAndRetainAllocation;
        civ6fix::SessionOptions options; options.monitorTimeoutMs = 1;
        civ6fix::FixSession session(platform, observer, options);
        tests.Expect(session.Run() == civ6fix::SessionResult::UnsupportedAfterProbeRestored &&
                     platform.installCalls == 1 && platform.restoreCalls == 1,
                     "ineffective compatible repair is reported unsupported only after an owned restoration");
        tests.Expect(observer.last.profileOwner == owned,
                     "completed UI status owns its generated compatibility profile after worker teardown");
    }
    for (const auto cleanup : {civ6fix::HookCleanupOutcome::ForeignOwnerNoWrite,
                              civ6fix::HookCleanupOutcome::UnreadableNoWrite,
                              civ6fix::HookCleanupOutcome::RestoreAttemptUnconfirmed,
                              civ6fix::HookCleanupOutcome::RestorePointerVerifiedProtectionUncertainRetainAllocation}) {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order); SilentObserver observer;
        auto compatible = civ6fix::kDx12Profile;
        compatible.supportState = civ6fix::SupportState::CompatibleProbe;
        platform.targetProfile = &compatible;
        platform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
        platform.targetRunState = civ6fix::TargetRunState::Running;
        platform.monitorSample = {true, 0, 2, 2}; platform.cleanupOutcome = cleanup;
        civ6fix::SessionOptions options; options.monitorTimeoutMs = 1;
        civ6fix::FixSession session(platform, observer, options);
        tests.Expect(session.Run() == civ6fix::SessionResult::UnsupportedAfterProbeCleanupUncertain,
                     "unsupported probe preserves uncertain or foreign ownership cleanup outcomes");
    }
    for (const int scenario : {0,1,2}) {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order); SilentObserver observer;
        auto compatible = civ6fix::kDx12Profile;
        compatible.supportState = civ6fix::SupportState::CompatibleProbe;
        platform.targetProfile = &compatible;
        platform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
        platform.targetRunState = civ6fix::TargetRunState::Running;
        platform.monitorSample = scenario==0 ? civ6fix::MonitorSample{true,0,4,4}
                                            : civ6fix::MonitorSample{true,1,2,2};
        if (scenario==2) platform.monitorSample.counter={civ6fix::ReadQuality::ValueReadFailed,299};
        civ6fix::SessionOptions options; options.monitorTimeoutMs=1;
        civ6fix::FixSession session(platform,observer,options);
        const auto expected = scenario==0 ? civ6fix::SessionResult::OnlineWithoutIntervention
                                        : civ6fix::SessionResult::MonitorTimedOutHookKept;
        tests.Expect(session.Run()==expected && platform.restoreCalls==0,
                     "compatible probe distinguishes natural online, intercepted timeout, and unreadable evidence");
    }
    {
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        SilentObserver observer;
        auto compatible = civ6fix::kDx12Profile;
        compatible.supportState = civ6fix::SupportState::CompatibleProbe;
        platform.targetProfile = &compatible;
        platform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
        platform.targetRunState = civ6fix::TargetRunState::Running;
        platform.monitorSample = {true, 1, 4, 4};
        civ6fix::FixSession session(platform, observer);
        tests.Expect(session.Run() == civ6fix::SessionResult::Fixed && platform.installCalls == 1,
                     "compatible updated EXE tries the existing repair before rejecting its build");
    }
}

int main() {
    TestRunner tests;
    TestUpdateStartup(tests);
    TestAutomaticCompatibility(tests);
    TestFailureBoundaries(tests);
    TestDetailedDiagnostics(tests);
    TestSessionReview(tests);
    TestDiscoveryAndPresentation(tests);
    std::vector<std::string> startupOrder;
    ListenerOrderObserver listenerObserver(startupOrder);
    ListenerOrderPlatform listenerPlatform(startupOrder);
    civ6fix::BuildProfile listenerCandidate = civ6fix::kDx12Profile;
    listenerCandidate.supportState = civ6fix::SupportState::ReadOnlyCandidate;
    listenerPlatform.targetProfile = &listenerCandidate;
    civ6fix::SessionOptions listenerOptions;
    listenerOptions.launchViaSteam = true;
    civ6fix::FixSession listenerSession(listenerPlatform, listenerObserver,
                                        listenerOptions);
    const auto listenerResult = listenerSession.Run();
    tests.Expect(listenerResult ==
                         civ6fix::SessionResult::CandidateDetectedReadOnly &&
                     startupOrder ==
                         std::vector<std::string>{"listening", "launch"},
                 "listener becomes active before any Steam launch or UI acknowledgement");

    std::vector<std::string> defaultStartupOrder;
    ListenerOrderObserver defaultListenerObserver(defaultStartupOrder);
    ListenerOrderPlatform defaultListenerPlatform(defaultStartupOrder);
    defaultListenerPlatform.targetProfile = &listenerCandidate;
    civ6fix::FixSession defaultListenerSession(
        defaultListenerPlatform, defaultListenerObserver);
    const auto defaultListenerResult = defaultListenerSession.Run();
    tests.Expect(
        defaultListenerResult ==
                civ6fix::SessionResult::CandidateDetectedReadOnly &&
            defaultStartupOrder == std::vector<std::string>{"listening"},
        "the public default listens without requesting a Steam launch");

    std::vector<std::string> explicitLaunchOrder;
    LaunchAtListeningObserver explicitLaunchObserver(explicitLaunchOrder);
    ListenerOrderPlatform explicitLaunchPlatform(explicitLaunchOrder);
    explicitLaunchPlatform.targetProfile = &listenerCandidate;
    civ6fix::FixSession explicitLaunchSession(
        explicitLaunchPlatform, explicitLaunchObserver);
    explicitLaunchObserver.session = &explicitLaunchSession;
    const auto explicitLaunchResult = explicitLaunchSession.Run();
    tests.Expect(
        explicitLaunchResult ==
                civ6fix::SessionResult::CandidateDetectedReadOnly &&
            explicitLaunchOrder ==
                std::vector<std::string>{"listening", "launch"},
        "an explicit Steam request is honored only after listening is active");

    std::vector<std::string> unknownOrder;
    ListenerOrderPlatform unknownPlatform(unknownOrder);
    unknownPlatform.targetProfile = nullptr;
    SilentObserver silentObserver;
    civ6fix::FixSession unknownSession(unknownPlatform, silentObserver,
                                      listenerOptions);
    tests.Expect(
        unknownSession.Run() == civ6fix::SessionResult::UnsupportedBuildNoWrite &&
            unknownPlatform.validationCalls == 0 &&
            unknownPlatform.installCalls == 0,
        "unknown target stops before runtime validation or hook installation");

    std::vector<std::string> unsupportedOrder;
    ListenerOrderPlatform unsupportedPlatform(unsupportedOrder);
    civ6fix::BuildProfile unsupportedProfile = civ6fix::kVerifiedDx11Profile;
    unsupportedProfile.supportState = civ6fix::SupportState::Unsupported;
    unsupportedPlatform.targetProfile = &unsupportedProfile;
    civ6fix::FixSession unsupportedSession(
        unsupportedPlatform, silentObserver, listenerOptions);
    tests.Expect(
        unsupportedSession.Run() ==
                civ6fix::SessionResult::UnsupportedBuildNoWrite &&
            unsupportedPlatform.installCalls == 0,
        "an explicit Unsupported profile cannot reach InstallGuard");

    std::vector<std::string> mismatchOrder;
    ListenerOrderPlatform mismatchPlatform(mismatchOrder);
    mismatchPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    mismatchPlatform.validationOutcome =
        civ6fix::RuntimeValidationOutcome::PeIdentityMismatch;
    civ6fix::FixSession mismatchSession(mismatchPlatform, silentObserver,
                                       listenerOptions);
    tests.Expect(
        mismatchSession.Run() == civ6fix::SessionResult::RuntimeMismatchNoWrite &&
            mismatchPlatform.installCalls == 0,
        "runtime mismatch fails closed before InstallGuard is called");

    ListenerOrderPlatform vectorFailure(mismatchOrder);
    vectorFailure.validationOutcome = civ6fix::RuntimeValidationOutcome::MutexLayoutMismatch;
    vectorFailure.validationError = 13;
    vectorFailure.validationProbe = civ6fix::VectorProbeState::InvalidLayout;
    vectorFailure.runtimeEvidence.issue = civ6fix::RuntimeIssue::VectorLayout;
    CapturingObserver vectorObserver;
    civ6fix::FixSession vectorSession(vectorFailure, vectorObserver, listenerOptions);
    const auto vectorResult = vectorSession.Run();
    const auto vectorReport = civ6fix::BuildShareableDiagnostic(L"test", vectorObserver.last, false);
    tests.Expect(vectorResult == civ6fix::SessionResult::RuntimeMismatchNoWrite &&
                     vectorFailure.installCalls == 0 &&
                     vectorReport.find(L"mutex-layout-mismatch；Win32=13") != std::wstring::npos &&
                     vectorReport.find(L"lock-vector-layout") != std::wstring::npos &&
                     vectorReport.find(L"MSVCP140.dll 文件版本：未采集") != std::wstring::npos &&
                     vectorReport.find(L"scripted validation") == std::wstring::npos &&
                     civ6fix::PresentPlayerStatus(vectorObserver.last).detail.find(L"锁向量") != std::wstring::npos,
                 "invalid vector has a specific redacted reason without inventing runtime evidence");

    using Issue = civ6fix::RuntimeIssue;
    const std::pair<Issue, const wchar_t*> issueCases[] = {
        {Issue::CountOffset, L"count-offset"}, {Issue::GameCodeSpan, L"game-code-span"},
        {Issue::GameCodeRead, L"game-code-read"}, {Issue::GameCodeMismatch, L"game-code-mismatch"},
        {Issue::RuntimeCodeRead, L"runtime-code-read"}, {Issue::RuntimeCodeMismatch, L"runtime-code-mismatch"},
        {Issue::VectorRead, L"lock-vector-read"}, {Issue::MutexPointer, L"mutex-pointer"},
        {Issue::MutexFields, L"mutex-fields"}, {Issue::None, L"unclassified"},
    };
    for (const auto& entry : issueCases) {
        ListenerOrderPlatform failure(mismatchOrder);
        failure.validationOutcome = civ6fix::RuntimeValidationOutcome::MutexLayoutMismatch;
        failure.validationError = 13;
        failure.runtimeEvidence = {entry.first, civ6fix::RuntimeFileVersion{14,52,37025,0}};
        CapturingObserver failureObserver;
        civ6fix::FixSession failureSession(failure, failureObserver, listenerOptions);
        const auto outcome = failureSession.Run();
        const auto report = civ6fix::BuildShareableDiagnostic(L"test", failureObserver.last, false);
        tests.Expect(outcome == civ6fix::SessionResult::RuntimeMismatchNoWrite &&
                         failure.installCalls == 0 && report.find(L"scripted validation") == std::wstring::npos &&
                         report.find(std::wstring(L"运行时子原因：") + entry.second + L"\r\n") != std::wstring::npos &&
                         report.find(L"MSVCP140.dll 文件版本：14.52.37025.0\r\n") != std::wstring::npos,
                     "typed runtime failure propagates without private details or writes");
    }

    std::vector<std::string> uncertainInstallOrder;
    ListenerOrderPlatform uncertainInstallPlatform(uncertainInstallOrder);
    uncertainInstallPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    uncertainInstallPlatform.installOutcome =
        civ6fix::GuardInstallOutcome::FailedStateUncertainAllocationRetained;
    civ6fix::FixSession uncertainInstallSession(
        uncertainInstallPlatform, silentObserver, listenerOptions);
    tests.Expect(
        uncertainInstallSession.Run() ==
            civ6fix::SessionResult::GuardInstallFailedStateUncertainAllocationRetained,
        "an ambiguous IAT publication is reported as uncertain instead of restored");

    std::vector<std::string> protectionInstallOrder;
    ListenerOrderPlatform protectionInstallPlatform(protectionInstallOrder);
    protectionInstallPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    protectionInstallPlatform.installOutcome =
        civ6fix::GuardInstallOutcome::FailedNoHookProtectionUncertain;
    civ6fix::FixSession protectionInstallSession(
        protectionInstallPlatform, silentObserver, listenerOptions);
    tests.Expect(
        protectionInstallSession.Run() == civ6fix::SessionResult::
            GuardInstallFailedNoHookProtectionUncertain,
        "a failed IAT page-protection restore has a truthful session result");

    std::vector<std::string> restoredProtectionInstallOrder;
    ListenerOrderPlatform restoredProtectionInstallPlatform(
        restoredProtectionInstallOrder);
    restoredProtectionInstallPlatform.targetProfile =
        &civ6fix::kVerifiedDx11Profile;
    restoredProtectionInstallPlatform.installOutcome = civ6fix::
        GuardInstallOutcome::FailedRestoredProtectionUncertainAllocationRetained;
    civ6fix::FixSession restoredProtectionInstallSession(
        restoredProtectionInstallPlatform, silentObserver, listenerOptions);
    tests.Expect(
        restoredProtectionInstallSession.Run() == civ6fix::SessionResult::
            GuardInstallFailedRestoredProtectionUncertainAllocationRetained,
        "a restored IAT with uncertain page protection has a truthful session result");

    std::vector<std::string> waitFailureOrder;
    ListenerOrderPlatform waitFailurePlatform(waitFailureOrder);
    waitFailurePlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    waitFailurePlatform.installOutcome = civ6fix::GuardInstallOutcome::Installed;
    waitFailurePlatform.targetRunState = civ6fix::TargetRunState::WaitFailed;
    civ6fix::FixSession waitFailureSession(waitFailurePlatform, silentObserver,
                                          listenerOptions);
    tests.Expect(
        waitFailureSession.Run() ==
            civ6fix::SessionResult::TargetWaitFailedHookKept,
        "WAIT_FAILED is distinct from target exit and keeps the published guard");

    std::vector<std::string> unchangedMonitorOrder;
    ListenerOrderPlatform unchangedMonitorPlatform(unchangedMonitorOrder);
    unchangedMonitorPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    unchangedMonitorPlatform.installOutcome =
        civ6fix::GuardInstallOutcome::Installed;
    unchangedMonitorPlatform.monitorReadsBeforeExit = 3;
    unchangedMonitorPlatform.monitorSample = {true, 0, 3, 3};
    MonitoringCountObserver monitoringCountObserver;
    civ6fix::FixSession unchangedMonitorSession(
        unchangedMonitorPlatform, monitoringCountObserver, listenerOptions);
    tests.Expect(
        unchangedMonitorSession.Run() == civ6fix::SessionResult::TargetExited &&
            monitoringCountObserver.monitoringUpdates == 2,
        "unchanged monitor samples do not flood observers or structured logs");

    std::vector<std::string> foreignCleanupOrder;
    ListenerOrderPlatform foreignCleanupPlatform(foreignCleanupOrder);
    foreignCleanupPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    foreignCleanupPlatform.installOutcome =
        civ6fix::GuardInstallOutcome::Installed;
    foreignCleanupPlatform.targetRunState = civ6fix::TargetRunState::Running;
    foreignCleanupPlatform.cleanupOutcome =
        civ6fix::HookCleanupOutcome::ForeignOwnerNoWrite;
    StopAtMonitoringObserver stopObserver;
    civ6fix::FixSession foreignCleanupSession(foreignCleanupPlatform,
                                              stopObserver, listenerOptions);
    stopObserver.session = &foreignCleanupSession;
    tests.Expect(
        foreignCleanupSession.Run() ==
                civ6fix::SessionResult::CancelledHookNotOwnedNoWrite &&
            foreignCleanupPlatform.restoreCalls == 1,
        "cancellation never overwrites a foreign IAT owner");

    std::vector<std::string> protectionCleanupOrder;
    ListenerOrderPlatform protectionCleanupPlatform(protectionCleanupOrder);
    protectionCleanupPlatform.targetProfile = &civ6fix::kVerifiedDx11Profile;
    protectionCleanupPlatform.installOutcome =
        civ6fix::GuardInstallOutcome::Installed;
    protectionCleanupPlatform.targetRunState =
        civ6fix::TargetRunState::Running;
    protectionCleanupPlatform.cleanupOutcome = civ6fix::HookCleanupOutcome::
        RestorePointerVerifiedProtectionUncertainRetainAllocation;
    StopAtMonitoringObserver protectionStopObserver;
    civ6fix::FixSession protectionCleanupSession(
        protectionCleanupPlatform, protectionStopObserver, listenerOptions);
    protectionStopObserver.session = &protectionCleanupSession;
    tests.Expect(
        protectionCleanupSession.Run() == civ6fix::SessionResult::
            CancelledOwnedHookRestoredProtectionUncertainAllocationRetained,
        "cancellation distinguishes a restored IAT from uncertain page protection");

    tests.Expect(
        civ6fix::DecideInstanceStartup(civ6fix::InstanceLockState::AlreadyOwned) ==
            civ6fix::InstanceStartupDecision::ActivateExistingAndExit,
        "second launcher activates the existing instance and exits");
    tests.Expect(civ6fix::ExitCodeForExistingInstance(true) != 0 &&
                     civ6fix::ExitCodeForExistingInstance(false) == 0,
                 "a headless duplicate instance does not report false success");

    const auto* dx11Profile = civ6fix::FindBuildProfile(
        L"CivilizationVI.exe",
        L"E7450823CC8E00468CFF7B9D7B97C63140EAE38AE1D774BA4EFA437556C42D63");
    tests.Expect(dx11Profile != nullptr &&
                     dx11Profile->supportState == civ6fix::SupportState::Verified,
                 "exact validated DX11 build selects a writable verified profile");
    tests.Expect(
        civ6fix::kVerifiedDx11Profile.fileSize == 21160312ULL &&
            civ6fix::kVerifiedDx11Profile.peTimestamp == 0x667C6FC6U &&
            civ6fix::kVerifiedDx11Profile.preferredImageBase == 0x140000000ULL &&
            civ6fix::kVerifiedDx11Profile.imageSize == 0x03704000U &&
            civ6fix::kVerifiedDx11Profile.dllCharacteristics == 0x8120U &&
            civ6fix::kVerifiedDx11Profile.mtxUnlockIatRva == 0x00F96E70U &&
            civ6fix::kVerifiedDx11Profile.opensslUnlockReturnRva == 0x00BCEEC5U &&
            civ6fix::kVerifiedDx11Profile.opensslLockVectorRva == 0x03551668U &&
            civ6fix::kVerifiedDx11Profile.discoveryGlobalRva == 0x03551700U &&
            civ6fix::kVerifiedDx11Profile.ssoGlobalRva == 0x03551598U &&
            civ6fix::kVerifiedDx11Profile.mutexOwnerOffset == 0x48U &&
            civ6fix::kVerifiedDx11Profile.mutexCountOffset == 0x4CU &&
            civ6fix::kVerifiedDx11Profile.opensslLockIndex == 18U,
        "DX11 Verified Profile keeps its complete audited contract");

    const auto* dx12Profile = civ6fix::FindBuildProfile(
        L"CivilizationVI_DX12.exe",
        L"C2C3D40B86260A541D8A4D38CB70D50D3406AE1DE374AFC382D1E42BC1342F1E");
    tests.Expect(
        dx12Profile != nullptr &&
            dx12Profile->supportState == civ6fix::SupportState::Verified &&
            civ6fix::DecideBuildUse(dx12Profile) ==
                civ6fix::BuildUseDecision::InstallVerifiedGuard,
        "exact validated DX12 build selects a writable verified profile");
    tests.Expect(
        civ6fix::kDx12Profile.fileSize == 21391464ULL &&
            civ6fix::kDx12Profile.peTimestamp == 0x667C7363U &&
            civ6fix::kDx12Profile.preferredImageBase == 0x140000000ULL &&
            civ6fix::kDx12Profile.imageSize == 0x0FE55000U &&
            civ6fix::kDx12Profile.dllCharacteristics == 0x8120U &&
            civ6fix::kDx12Profile.mtxUnlockIatRva == 0x00FA5E78U &&
            civ6fix::kDx12Profile.opensslUnlockReturnRva == 0x00BDDA15U &&
            civ6fix::kDx12Profile.opensslLockVectorRva == 0x0FCA0FE8U &&
            civ6fix::kDx12Profile.discoveryGlobalRva == 0x0FCA1080U &&
            civ6fix::kDx12Profile.ssoGlobalRva == 0x0FCA0F18U &&
            civ6fix::kDx12Profile.mutexOwnerOffset == 0x48U &&
            civ6fix::kDx12Profile.mutexCountOffset == 0x4CU &&
            civ6fix::kDx12Profile.opensslLockIndex == 18U,
        "DX12 Verified Profile keeps its complete audited contract");

    const auto* dx11Profile1272 = civ6fix::FindBuildProfile(
        L"CivilizationVI.exe",
        L"D1A0CFD439E7451BE515F47595CFA0B6B983F56D1FAF4EA434A4CE3B21491EBE");
    tests.Expect(dx11Profile1272 == &civ6fix::kDx11Profile_1_0_12_72 &&
                     dx11Profile1272->supportState ==
                         civ6fix::SupportState::Verified && dx11Profile1272->requireDirectUnlockCall &&
                     civ6fix::DecideBuildUse(dx11Profile1272) ==
                         civ6fix::BuildUseDecision::InstallVerifiedGuard,
                 "exact 1.0.12.72 DX11 contract requires live unlock instruction validation");
    tests.Expect(
        civ6fix::kDx11Profile_1_0_12_72.fileSize == 21189480ULL &&
            civ6fix::kDx11Profile_1_0_12_72.peTimestamp == 0x6AE8EA29U &&
            civ6fix::kDx11Profile_1_0_12_72.preferredImageBase == 0x140000000ULL &&
            civ6fix::kDx11Profile_1_0_12_72.imageSize == 0x0370C000U &&
            civ6fix::kDx11Profile_1_0_12_72.dllCharacteristics == 0x8120U &&
            civ6fix::kDx11Profile_1_0_12_72.mtxUnlockIatRva == 0x00F97E70U &&
            civ6fix::kDx11Profile_1_0_12_72.opensslUnlockReturnRva == 0x00BCF1E5U &&
            civ6fix::kDx11Profile_1_0_12_72.opensslLockVectorRva == 0x03552668U &&
            civ6fix::kDx11Profile_1_0_12_72.discoveryGlobalRva == 0x03552700U &&
            civ6fix::kDx11Profile_1_0_12_72.ssoGlobalRva == 0x03552598U &&
            civ6fix::kDx11Profile_1_0_12_72.mutexOwnerOffset == 0x48U &&
            civ6fix::kDx11Profile_1_0_12_72.mutexCountOffset == 0x4CU &&
            civ6fix::kDx11Profile_1_0_12_72.opensslLockIndex == 18U,
        "1.0.12.72 DX11 candidate retains the contributed metadata");

    const auto* dx12Profile1272 = civ6fix::FindBuildProfile(
        L"CivilizationVI_DX12.exe",
        L"1ADB1A2BCA31F9DB6BE14D6E22D30D2DFCB6DCD8DE3ABD9A81E7BEA396B39417");
    tests.Expect(dx12Profile1272 == &civ6fix::kDx12Profile_1_0_12_72 &&
                     dx12Profile1272->supportState ==
                         civ6fix::SupportState::Verified && dx12Profile1272->requireDirectUnlockCall &&
                     civ6fix::DecideBuildUse(dx12Profile1272) ==
                         civ6fix::BuildUseDecision::InstallVerifiedGuard,
                 "exact 1.0.12.72 DX12 contract requires live unlock instruction validation");
    tests.Expect(
        civ6fix::kDx12Profile_1_0_12_72.fileSize == 21420896ULL &&
            civ6fix::kDx12Profile_1_0_12_72.peTimestamp == 0x6AE8DE31U &&
            civ6fix::kDx12Profile_1_0_12_72.preferredImageBase == 0x140000000ULL &&
            civ6fix::kDx12Profile_1_0_12_72.imageSize == 0x0FE5D000U &&
            civ6fix::kDx12Profile_1_0_12_72.dllCharacteristics == 0x8120U &&
            civ6fix::kDx12Profile_1_0_12_72.mtxUnlockIatRva == 0x00FA6E78U &&
            civ6fix::kDx12Profile_1_0_12_72.opensslUnlockReturnRva == 0x00BDD8F5U &&
            civ6fix::kDx12Profile_1_0_12_72.opensslLockVectorRva == 0x0FCA1FE8U &&
            civ6fix::kDx12Profile_1_0_12_72.discoveryGlobalRva == 0x0FCA2080U &&
            civ6fix::kDx12Profile_1_0_12_72.ssoGlobalRva == 0x0FCA1F18U &&
            civ6fix::kDx12Profile_1_0_12_72.mutexOwnerOffset == 0x48U &&
            civ6fix::kDx12Profile_1_0_12_72.mutexCountOffset == 0x4CU &&
            civ6fix::kDx12Profile_1_0_12_72.opensslLockIndex == 18U,
        "1.0.12.72 DX12 candidate retains the contributed metadata");
    tests.Expect(
        civ6fix::FindBuildProfile(
            L"CivilizationVI_DX12.exe",
            L"D1A0CFD439E7451BE515F47595CFA0B6B983F56D1FAF4EA434A4CE3B21491EBE") ==
            nullptr,
        "a known hash presented under the wrong executable name is not selected");
    civ6fix::BuildProfile experimentalDx12 = civ6fix::kDx12Profile;
    for (const auto* verified : {dx11Profile1272, dx12Profile1272}) {
        auto readOnly=*verified;
        readOnly.supportState=civ6fix::SupportState::ReadOnlyCandidate;
        std::vector<std::string> order;
        ListenerOrderPlatform platform(order);
        platform.targetProfile = &readOnly;
        SilentObserver observer;
        civ6fix::FixSession session(platform, observer);
        tests.Expect(session.Run() == civ6fix::SessionResult::CandidateDetectedReadOnly &&
                         platform.validationCalls == 1 && platform.installCalls == 0,
                     "new game profile stops before guard installation after validation");
    }
    experimentalDx12.supportState = civ6fix::SupportState::Experimental;
    tests.Expect(
        civ6fix::DecideBuildUse(&experimentalDx12) ==
            civ6fix::BuildUseDecision::ObserveCandidateReadOnly,
        "an experimental profile remains read-only in the public build");
    tests.Expect(
        civ6fix::DecideBuildUse(civ6fix::FindBuildProfile(
            L"CivilizationVI.exe",
            L"0000000000000000000000000000000000000000000000000000000000000000")) ==
            civ6fix::BuildUseDecision::RejectUnknownNoWrite,
        "unknown game hash is rejected before any process write");

    tests.Expect(
        civ6fix::DecideRuntimeFileIdentity({true, true, false, true}) ==
            civ6fix::RuntimeFileIdentityDecision::RejectDigestMismatch,
        "runtime digest mismatch denies writes even when metadata still matches");
    tests.Expect(
        civ6fix::DecideRuntimeFileIdentity({true, true, true, true}) ==
            civ6fix::RuntimeFileIdentityDecision::AcceptExactIdentity,
        "runtime writes require fingerprint, size, digest, and main-module binding");
    tests.Expect(
        civ6fix::DecideRuntimeProcessIdentity({true, false, true}) ==
            civ6fix::RuntimeProcessIdentityDecision::RejectCreationTimeMismatch,
        "a recycled PID cannot inherit a scanned target identity");
    tests.Expect(
        civ6fix::DecideRuntimeProcessIdentity({true, true, true}) ==
            civ6fix::RuntimeProcessIdentityDecision::AcceptSameProcess,
        "runtime validation accepts the scanned PID only with matching creation time and path");
    tests.Expect(
        civ6fix::DecideRuntimeLibraryIdentity({true, false, true, true}) ==
            civ6fix::RuntimeLibraryIdentityDecision::RejectSystemPathMismatch,
        "an app-local MSVCP140.dll is rejected even when its export and image checks match");
    tests.Expect(
        civ6fix::DecideRuntimeLibraryIdentity({true, true, true, true}) ==
            civ6fix::RuntimeLibraryIdentityDecision::AcceptExactIdentity,
        "the runtime library contract accepts only the exact System32 export in executable image memory");
    tests.Expect(
        civ6fix::DecideRuntimeLibraryIdentity({true, true, false, true}) ==
            civ6fix::RuntimeLibraryIdentityDecision::RejectExportMismatch,
        "a System32 module with the wrong _Mtx_unlock export target is rejected");
    tests.Expect(
        civ6fix::DecideRuntimeIatTarget(false, false) ==
                civ6fix::RuntimeIatDecision::KeepWaiting &&
            civ6fix::DecideRuntimeIatTarget(true, false) ==
                civ6fix::RuntimeIatDecision::AcceptExactTarget &&
            civ6fix::DecideRuntimeIatTarget(false, true) ==
                civ6fix::RuntimeIatDecision::RejectMismatch,
        "a transient loader IAT owner is retried but a persistent mismatch fails closed");
    tests.Expect(
        !civ6fix::IsRvaSpanWithinImage(0x1000, 0x0FFC,
                                       sizeof(std::uintptr_t)),
        "an IAT pointer that crosses the remote image boundary is rejected");
    tests.Expect(
        civ6fix::IsPointerVectorIndexAvailable(0x1000, 0x1100, 18) &&
            !civ6fix::IsPointerVectorIndexAvailable(0x1000, 0x1101, 18) &&
            !civ6fix::IsPointerVectorIndexAvailable(0x1000, 0x1080, 18),
        "the optional mutex probe rejects misaligned or undersized vectors");
    tests.Expect(
        civ6fix::IsAddressAdditionSafe(
            (std::numeric_limits<std::uintptr_t>::max)() - 3U, 3U) &&
            !civ6fix::IsAddressAdditionSafe(
                (std::numeric_limits<std::uintptr_t>::max)() - 3U, 4U),
        "remote pointer arithmetic cannot wrap into a different address range");

    const auto ownedCleanup = civ6fix::PlanHookCleanup(
        true, civ6fix::IatOwnership::OwnedBySession);
    tests.Expect(ownedCleanup.restoreOriginalIat &&
                     !ownedCleanup.freeRemoteAllocation,
                 "cancellation restores only the owned IAT and never hot-frees code");

    tests.Expect(
        civ6fix::EvaluatePointerPatch({true, true, false, true, true}) ==
            civ6fix::PointerPatchOutcome::ProtectionRestoreFailed,
        "page protection restoration failure makes an IAT patch fail");
    tests.Expect(
        civ6fix::EvaluatePointerPatch({true, false, true, true, false, false}) ==
            civ6fix::PointerPatchOutcome::OwnershipChanged,
        "IAT ownership change aborts the write instead of overwriting a foreign hook");
    tests.Expect(
        !civ6fix::CanFreeGuardAfterFailedPublish(
            {true, false, true, false, false, true}, 0, 0x1234),
        "ambiguous partial IAT write never permits freeing guard memory");
    tests.Expect(
        civ6fix::CanFreeGuardAfterFailedPublish(
            {false, false, false, false, false, true}, 0, 0x1234),
        "guard memory may be freed when page protection failed before any publish attempt");
    tests.Expect(
        civ6fix::DecideFailedPublishDisposition(
            {true, false, true, true, false, true}, 0x12AA, 0x1234,
            false, {}, 0) ==
            civ6fix::FailedPublishDisposition::StateUncertainRetainAllocation,
        "a partial pointer value is preserved as uncertain and retains guard memory");
    tests.Expect(
        civ6fix::DecideFailedPublishDisposition(
            {true, false, false, true, false, false}, 0x7777, 0x1234,
            false, {}, 0) ==
            civ6fix::FailedPublishDisposition::
                NoHookProtectionUncertainSafeToFree,
        "a failed page-protection restore is not hidden when no hook was published");
    tests.Expect(
        civ6fix::DecideFailedPublishDisposition(
            {true, true, true, true, true, true}, 0x5678, 0x1234,
            true, {true, true, true, true, true, true}, 0x1234) ==
            civ6fix::FailedPublishDisposition::OriginalRestoredRetainAllocation,
        "a failed publish is called restored only after final readback sees the original target");
    tests.Expect(
        civ6fix::DecideFailedPublishDisposition(
            {true, true, false, true, true, true}, 0x5678, 0x1234,
            true, {true, true, false, true, true, true}, 0x1234) ==
            civ6fix::FailedPublishDisposition::
                OriginalRestoredProtectionUncertainRetainAllocation,
        "restoring the original pointer does not hide uncertain page protection");

    tests.Expect(
        civ6fix::DecidePreflight(civ6fix::GamePresence::Running,
                                 civ6fix::BuildCompatibility::Compatible) ==
            civ6fix::PreflightDecision::RefuseExistingGame,
        "running game is refused without side effects");
    tests.Expect(
        civ6fix::DecidePreflight(civ6fix::GamePresence::Unknown,
                                 civ6fix::BuildCompatibility::Compatible) ==
            civ6fix::PreflightDecision::RefuseProcessScanFailure,
        "unavailable process scan fails closed");
    tests.Expect(
        civ6fix::DecidePreflight(civ6fix::GamePresence::NotRunning,
                                 civ6fix::BuildCompatibility::Incompatible) ==
            civ6fix::PreflightDecision::RejectBuild,
        "incompatible game build is rejected");
    tests.Expect(
        civ6fix::DecidePreflight(civ6fix::GamePresence::NotRunning,
                                 civ6fix::BuildCompatibility::Compatible) ==
            civ6fix::PreflightDecision::LaunchAndProtect,
        "compatible stopped game may be launched and protected");

    tests.Expect(
        civ6fix::DecideMonitoring({1, 4, 4, false, false}) ==
            civ6fix::MonitorDecision::DetachAndKeepHook,
        "online success detaches polling and keeps hook");
    tests.Expect(
        civ6fix::DecideMonitoring({0, 4, 4, false, false}) ==
            civ6fix::MonitorDecision::DetachOnlineWithoutIntervention,
        "naturally online state detaches polling without claiming intervention");
    tests.Expect(
        civ6fix::DecideMonitoring({1, 4, 3, false, false}) ==
            civ6fix::MonitorDecision::ContinueMonitoring,
        "monitor waits for both Discovery and SSO");
    tests.Expect(
        civ6fix::DecideMonitoring({0, 3, 3, true, false}) ==
            civ6fix::MonitorDecision::DetachTimedOutAndKeepHook,
        "timeout stops polling and keeps in-game hook");
    tests.Expect(
        civ6fix::DecideMonitoring({1, 4, 4, false, true}) ==
            civ6fix::MonitorDecision::RestoreAndStop,
        "explicit cancellation restores original IAT even at success boundary");

    constexpr std::uintptr_t expectedReturn = 0x140BCEEC5ULL;
    tests.Expect(civ6fix::ShouldSkipUnlock(expectedReturn, expectedReturn, 0),
                 "exact invalid OpenSSL unlock is skipped");
    tests.Expect(civ6fix::ShouldSkipUnlock(expectedReturn, expectedReturn, -1),
                 "already-underflowed OpenSSL unlock is skipped");
    tests.Expect(!civ6fix::ShouldSkipUnlock(expectedReturn, expectedReturn, 1),
                 "normal count=1 release is forwarded");
    tests.Expect(!civ6fix::ShouldSkipUnlock(expectedReturn + 1, expectedReturn, 0),
                 "unrelated caller is forwarded even with count=0");

    constexpr std::uint64_t counterAddress = 0x3333333344444444ULL;
    constexpr std::uint64_t originalUnlock = 0x5555555566666666ULL;
    const auto stub = civ6fix::BuildUnlockGuard(expectedReturn, counterAddress,
                                                 originalUnlock);
    tests.Expect(stub.size() == 51, "unlock guard has audited 51-byte layout");
    tests.Expect(ReadImmediate64(stub, 2) == expectedReturn,
                 "stub embeds exact callback return address");
    tests.Expect(ReadImmediate64(stub, 24) == counterAddress,
                 "stub embeds remote counter address");
    tests.Expect(ReadImmediate64(stub, 41) == originalUnlock,
                 "stub embeds original unlock address");
    tests.Expect(stub.size() > 21 && stub[14] == 0x75 && stub[15] == 0x17 &&
                      stub[20] == 0x7F && stub[21] == 0x11,
                  "both guard branches land on audited forward path");
    const auto customMutexLayoutStub = civ6fix::BuildUnlockGuard(
        expectedReturn, counterAddress, originalUnlock, 0x44);
    tests.Expect(customMutexLayoutStub.size() == 51 &&
                     customMutexLayoutStub[18] == 0x44,
                 "guard mutex count displacement comes from its Build Profile");

    return tests.Finish();
}

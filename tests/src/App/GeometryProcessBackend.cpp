// SPDX-License-Identifier: LGPL-2.1-or-later

#ifdef _WIN32
# ifndef NOMINMAX
#  define NOMINMAX
# endif
// App_tests_run defines DATADIR as a string literal. The Windows SDK uses
// DATADIR as an enum typedef in objidl.h; this translation unit does not use it.
# undef DATADIR
# include <windows.h>
#endif

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/GeometryArchive.h>
#include <App/GeometryJobManager.h>
#include <App/GeometryProcessBackend.h>
#include <App/GeometryWorkerMain.h>
#include <src/TimeScale.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#ifndef _WIN32
# include <cerrno>
# include <csignal>
# include <sys/types.h>
# include <unistd.h>
#endif

using namespace App;
using namespace std::chrono_literals;

namespace App::Internal
{

class GeometryProcessBackendTestAccess
{
public:
    static void start(GeometryJobManager& manager,
                      const std::filesystem::path& executable,
                      const std::filesystem::path& root,
                      const std::chrono::milliseconds startupHeartbeat
                      = GeometryProcessBackendOptions {}.startupHeartbeatTimeout,
                      const std::chrono::milliseconds heartbeat = 2s,
                      std::function<void(GeometryJobId, const GeometryJobProgress&)>
                          progressPublished = {})
    {
        GeometryProcessBackendOptions options;
        options.executable = executable;
        options.workspaceRoot = root;
        options.pollInterval = 5ms;
        options.startupHeartbeatTimeout = tests::scaledTimeout(startupHeartbeat);
        options.heartbeatTimeout = tests::scaledTimeout(heartbeat);
        options.terminationGrace = tests::scaledTimeout(250ms);
        options.completedArtifactRetention = 1h;
        options.progressPublished = std::move(progressPublished);
        manager.startProcessBackend(std::move(options));
    }

    static void startWithPreparedHook(GeometryJobManager& manager,
                                      const std::filesystem::path& executable,
                                      const std::filesystem::path& root,
                                      std::function<void(GeometryJobId)> workerPrepared)
    {
        GeometryProcessBackendOptions options;
        options.executable = executable;
        options.workspaceRoot = root;
        options.pollInterval = 5ms;
        options.workerPrepared = std::move(workerPrepared);
        manager.startProcessBackend(std::move(options));
    }

    static void stop(GeometryJobManager& manager)
    {
        manager._processBackend.reset();
    }
};

}  // namespace App::Internal

namespace
{

// gtest never calls Application::destruct(), so the backend that the
// Application constructor starts would still be dispatching while exit() runs
// the static destructors of Qt and FreeCAD. Stop it after the last test: its
// dispatcher joins every job thread, and this thread joins the dispatcher.
// Helgrind's App target relies on that ordering (see helgrind-targets.txt).
class ApplicationGeometryBackendEnvironment: public ::testing::Environment
{
public:
    void TearDown() override
    {
        if (App::Application::isInitialized()) {
            App::Internal::GeometryProcessBackendTestAccess::stop(
                App::GetApplication().geometryJobManager()
            );
        }
    }
};

[[maybe_unused]] ::testing::Environment* const applicationGeometryBackendEnvironment
    = ::testing::AddGlobalTestEnvironment(new ApplicationGeometryBackendEnvironment);

}  // namespace

namespace
{

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        static std::atomic<std::uint64_t> sequence {1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path()
            / ("freecad-process-test-" + std::to_string(stamp) + "-"
               + std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    std::filesystem::path path;
};

class ScopedEnvironment
{
public:
    ScopedEnvironment(std::string nameValue, const std::string& value)
        : name(std::move(nameValue))
    {
        if (const char* current = std::getenv(name.c_str())) {
            previous = current;
        }
        set(value);
    }

    ~ScopedEnvironment()
    {
        if (previous) {
            set(*previous);
        }
        else {
#ifdef _WIN32
            static_cast<void>(_putenv_s(name.c_str(), ""));
#else
            static_cast<void>(unsetenv(name.c_str()));
#endif
        }
    }

    ScopedEnvironment(const ScopedEnvironment&) = delete;
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

private:
    void set(const std::string& value) const
    {
#ifdef _WIN32
        EXPECT_EQ(_putenv_s(name.c_str(), value.c_str()), 0);
#else
        EXPECT_EQ(setenv(name.c_str(), value.c_str(), 1), 0);
#endif
    }

    std::string name;
    std::optional<std::string> previous;
};

// A job's deadline counts from submit, and before each worker starts the backend
// hashes the worker and libFreeCADApp (over 100 MB in a debug build).  On a loaded
// test machine that can take more than 10 s.  Only tests about deadlines pass a
// short lifetime; for every other job the deadline must not be what ends it.
constexpr std::chrono::milliseconds installedWorkerLifetime = 120s;

GeometryJobRequest request(const std::string& operation,
                           const std::chrono::milliseconds lifetime = installedWorkerLifetime)
{
    GeometryJobRequest value;
    value.operationType = operation;
    value.coalescing = GeometryJobCoalescing::None;
    value.inputDigest.assign(64, 'a');
    value.deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(lifetime);
    return value;
}

GeometryArchive archive()
{
    GeometryArchive value;
    value.sections = {{"payload", {1, 3, 3, 7}}};
    return value;
}

bool terminal(const GeometryJobState state) noexcept
{
    return state == GeometryJobState::Completed || state == GeometryJobState::Cancelled
        || state == GeometryJobState::DeadlineExceeded
        || state == GeometryJobState::WorkerCrashed
        || state == GeometryJobState::WorkerOutOfMemory || state == GeometryJobState::Failed;
}

std::optional<GeometryJobStatus> waitForTerminal(GeometryJobManager& manager,
                                                 const GeometryJobId id,
                                                 const std::chrono::milliseconds timeout = 30s)
{
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto status = manager.status(id);
        if (status && terminal(status->state)) {
            return status;
        }
        std::this_thread::sleep_for(5ms);
    }
    return std::nullopt;
}

bool waitForProgress(GeometryJobManager& manager,
                     const GeometryJobId id,
                     const std::chrono::milliseconds timeout,
                     const double above = 0.0)
{
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto status = manager.status(id);
        if (status && status->progress.fraction > above) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

bool waitForNoJobDirectories(const std::filesystem::path& root,
                             const std::chrono::milliseconds timeout = 5s)
{
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
        bool found = false;
        std::error_code error;
        for (std::filesystem::directory_iterator iterator(root, error), end;
             !error && iterator != end;
             iterator.increment(error)) {
            if (iterator->is_directory(error)
                && iterator->path().filename().string().starts_with("job-")) {
                found = true;
                break;
            }
        }
        if (!found) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

std::optional<unsigned long> readChildPid(const std::filesystem::path& root)
{
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator iterator(root, error), end;
         !error && iterator != end;
         iterator.increment(error)) {
        if (iterator->is_regular_file(error)
            && iterator->path().filename() == "result.fcg.child-pid") {
            std::ifstream pid(iterator->path());
            unsigned long value = 0;
            if (pid >> value && value != 0) {
                return value;
            }
        }
    }
    return std::nullopt;
}

class HeartbeatSignal
{
public:
    void publish(const GeometryJobProgress& progress)
    {
        if (progress.fraction <= 0.05) {
            return;
        }
        {
            std::lock_guard lock(mutex);
            observed = true;
        }
        condition.notify_all();
    }

    bool wait(const std::chrono::milliseconds timeout = 30s)
    {
        std::unique_lock lock(mutex);
        return condition.wait_for(lock,
                                  tests::scaledTimeout(timeout),
                                  [this] { return observed; });
    }

private:
    std::mutex mutex;
    std::condition_variable condition;
    bool observed {false};
};

bool processIsAlive(const unsigned long processId)
{
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        return false;
    }
    DWORD exitCode = 0;
    const bool alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
# ifdef __linux__
    // kill(pid, 0) also succeeds for a terminated zombie awaiting adoption or
    // reaping by the container's PID 1.  Such a process cannot execute and is
    // not a surviving worker; distinguish it from a live descendant.
    std::ifstream stat("/proc/" + std::to_string(processId) + "/stat");
    std::string record;
    if (stat && std::getline(stat, record)) {
        const auto commandEnd = record.rfind(") ");
        if (commandEnd != std::string::npos && commandEnd + 2 < record.size()) {
            const char state = record[commandEnd + 2];
            if (state == 'Z' || state == 'X') {
                return false;
            }
        }
    }
# endif
    return ::kill(static_cast<pid_t>(processId), 0) == 0 || errno == EPERM;
#endif
}

bool waitForDead(const unsigned long processId,
                 const std::chrono::milliseconds timeout = 5s)
{
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!processIsAlive(processId)) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return !processIsAlive(processId);
}

std::uint64_t currentProcessId()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

std::filesystem::path installedWorkerPath()
{
    const char* overridePath = std::getenv("FREECAD_GEOMETRY_TEST_INSTALLED_WORKER");
    return overridePath && *overridePath ? std::filesystem::path(overridePath)
                                         : std::filesystem::path(GEOMETRY_INSTALLED_WORKER_PATH);
}

}  // namespace

TEST(GeometryProcessBackendTest, installedFreeCADCmdRoundTripsAValidatedProbe)
{
    TemporaryDirectory directory;
    const std::filesystem::path worker = installedWorkerPath();
    ASSERT_TRUE(std::filesystem::is_regular_file(worker)) << worker;
    const auto unicodeRoot = directory.path / std::filesystem::u8path("géométrie-路径");
    std::filesystem::create_directories(unicodeRoot);
    GeometryJobManager manager(1, 4);
    Internal::GeometryProcessBackendTestAccess::start(manager, worker, unicodeRoot);

    const auto id = manager.submit(
        request("FreeCAD.Internal.GeometryProbe", installedWorkerLifetime),
        archive()
    );
    EXPECT_TRUE(waitForProgress(manager, id, 250ms));
    const auto status = waitForTerminal(manager, id, installedWorkerLifetime + 30s);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->state, GeometryJobState::Completed) << status->diagnostic;
    auto result = manager.takeResult(id);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->state, GeometryJobState::Completed);
    EXPECT_FALSE(result->resultArtifact.empty());
    EXPECT_EQ(result->resultDigest.size(), 64U);

    GeometryArchiveExpectation expected;
    expected.kind = GeometryArchiveKind::Result;
    expected.jobId = id;
    expected.operationType = "FreeCAD.Internal.GeometryProbe";
    expected.buildFingerprint = Internal::geometryWorkerBuildFingerprint(worker);
    expected.inputDigest.assign(64, 'a');
    const auto decoded = GeometryArchiveCodec::readValidated(result->resultArtifact, expected);
    ASSERT_TRUE(decoded.success()) << decoded.error.code << ": " << decoded.error.message;
    ASSERT_EQ(decoded.archive->sections.size(), 1U);
    EXPECT_EQ(decoded.archive->sections.front().bytes,
              (std::vector<std::uint8_t> {1, 3, 3, 7}));
    EXPECT_TRUE(waitForNoJobDirectories(unicodeRoot));
}

TEST(GeometryProcessBackendTest, applicationHeartbeatLimitsFollowTheTimeScale)
{
    constexpr auto variable = "FREECAD_GEOMETRY_WORKER_TIME_SCALE";
    const App::Internal::GeometryProcessBackendOptions defaults;
    const auto expectScale = [&](const char* value, const int scale) {
        const ScopedEnvironment environment(variable, value);
        const auto options = App::Internal::applicationGeometryProcessBackendOptions();
        EXPECT_EQ(options.startupHeartbeatTimeout, defaults.startupHeartbeatTimeout * scale) << value;
        EXPECT_EQ(options.heartbeatTimeout, defaults.heartbeatTimeout * scale) << value;
    };
    expectScale("20", 20);
    expectScale("0", 1);
    expectScale("-5", 1);
    expectScale("fast", 1);
    expectScale("1000", 100);
}

TEST(GeometryProcessBackendTest, defaultJobDeadlineFollowsTheTimeScale)
{
    using namespace std::chrono_literals;

    const auto expectDeadline = [](const char* scale, const std::chrono::minutes expected) {
        const ScopedEnvironment environment("FREECAD_GEOMETRY_WORKER_TIME_SCALE", scale);
        App::GeometryJobManager manager(1, 1);
        App::GeometryJobRequest request;
        request.operationType = "test.geometry";
        request.coalescingKey = "default-deadline";
        request.inputDigest = "digest";
        const auto before = std::chrono::steady_clock::now();
        const auto status = manager.status(manager.submit(std::move(request)));
        const auto after = std::chrono::steady_clock::now();
        ASSERT_TRUE(status.has_value());
        EXPECT_GE(status->deadline, before + expected) << scale;
        EXPECT_LE(status->deadline, after + expected) << scale;
    };
    expectDeadline("1", 5min);
    expectDeadline("20", 100min);
}

TEST(GeometryProcessBackendTest, installedWorkerDoesNotLoadTheLiveGuiUserProfile)
{
    TemporaryDirectory directory;
    const std::filesystem::path worker = installedWorkerPath();
    ASSERT_TRUE(std::filesystem::is_regular_file(worker)) << worker;

    const auto inheritedProfile = directory.path / "live-gui-profile";
    const auto poison = inheritedProfile / "Mod" / "InheritedProfilePoison";
    const auto marker = directory.path / "inherited-profile-loaded";
    const auto pythonPath = inheritedProfile / "python-path";
    const auto pythonMarker = directory.path / "inherited-python-path-loaded";
    std::filesystem::create_directories(poison);
    std::filesystem::create_directories(pythonPath);
    {
        std::ofstream init(poison / "Init.py", std::ios::out | std::ios::trunc);
        init << "from pathlib import Path\n"
             << "Path('" << marker.generic_string() << "').write_text('loaded')\n";
        ASSERT_TRUE(init);
    }
    {
        std::ofstream sitecustomize(
            pythonPath / "sitecustomize.py", std::ios::out | std::ios::trunc);
        sitecustomize << "from pathlib import Path\n"
                      << "Path('" << pythonMarker.generic_string()
                      << "').write_text('loaded')\n";
        ASSERT_TRUE(sitecustomize);
    }

    const auto profile = inheritedProfile.string();
    ScopedEnvironment home("HOME", profile);
    ScopedEnvironment userProfile("USERPROFILE", profile);
    ScopedEnvironment appData("APPDATA", profile);
    ScopedEnvironment localAppData("LOCALAPPDATA", profile);
    ScopedEnvironment xdgConfig("XDG_CONFIG_HOME", profile);
    ScopedEnvironment xdgData("XDG_DATA_HOME", profile);
    ScopedEnvironment xdgCache("XDG_CACHE_HOME", profile);
    ScopedEnvironment freecadHome("FREECAD_USER_HOME", profile);
    ScopedEnvironment freecadData("FREECAD_USER_DATA", profile);
    ScopedEnvironment freecadTemp("FREECAD_USER_TEMP", profile);
    ScopedEnvironment pythonHome("PYTHONHOME", profile);
    ScopedEnvironment pythonPathEnvironment("PYTHONPATH", pythonPath.string());
    ScopedEnvironment pythonStartup("PYTHONSTARTUP", (pythonPath / "sitecustomize.py").string());
    ScopedEnvironment pythonInspect("PYTHONINSPECT", "1");
    ScopedEnvironment controlToken("PART3_LOCAL_CONTROL_TOKEN", "must-not-reach-worker");
    ScopedEnvironment controlEndpoint("PART3_CONTROL_ENDPOINT_DIR", profile);

    GeometryJobManager manager(1, 2);
    const auto root = directory.path / "geometry-jobs";
    std::filesystem::create_directories(root);
    Internal::GeometryProcessBackendTestAccess::start(manager, worker, root);
    const auto id = manager.submit(
        request("FreeCAD.Internal.GeometryProbe", installedWorkerLifetime),
        archive()
    );
    const auto status = waitForTerminal(manager, id, installedWorkerLifetime + 30s);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->state, GeometryJobState::Completed) << status->diagnostic;
    EXPECT_FALSE(std::filesystem::exists(marker));
    EXPECT_FALSE(std::filesystem::exists(pythonMarker));
    EXPECT_TRUE(waitForNoJobDirectories(root));
}

TEST(GeometryProcessBackendTest, janitorRemovesOnlyDeadOwnedWorkspaces)
{
    TemporaryDirectory directory;
    const auto stale = directory.path / "job-stale";
    const auto live = directory.path / "job-live";
    std::filesystem::create_directories(stale);
    std::filesystem::create_directories(live);
    {
        std::ofstream owner(stale / ".freecad-geometry-owner");
        owner << std::numeric_limits<unsigned long>::max() << '\n';
    }
    {
        std::ofstream owner(live / ".freecad-geometry-owner");
        owner << currentProcessId() << '\n';
    }
    GeometryJobManager manager(1, 1);
    Internal::GeometryProcessBackendTestAccess::start(
        manager, GEOMETRY_PROCESS_TEST_WORKER_PATH, directory.path);
    EXPECT_FALSE(std::filesystem::exists(stale));
    EXPECT_TRUE(std::filesystem::is_directory(live));
}

TEST(GeometryProcessBackendTest, classifiesCrashOomTimeoutAndLostHeartbeat)
{
    TemporaryDirectory directory;
    GeometryJobManager manager(1, 8);
    Internal::GeometryProcessBackendTestAccess::start(
        manager, GEOMETRY_PROCESS_TEST_WORKER_PATH, directory.path, 150ms, 2s);

    const auto crash = manager.submit(request("Test.Crash"), archive());
    auto state = waitForTerminal(manager, crash);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->state, GeometryJobState::WorkerCrashed);
    ASSERT_TRUE(manager.takeResult(crash).has_value());

    const auto oom = manager.submit(request("Test.OutOfMemory"), archive());
    state = waitForTerminal(manager, oom);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->state, GeometryJobState::WorkerOutOfMemory);
    ASSERT_TRUE(manager.takeResult(oom).has_value());

    const auto timeout = manager.submit(request("Test.Hang", 150ms), archive());
    state = waitForTerminal(manager, timeout);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->state, GeometryJobState::DeadlineExceeded);
    ASSERT_TRUE(manager.takeResult(timeout).has_value());

    const auto noHeartbeat = manager.submit(request("Test.NoHeartbeat"), archive());
    state = waitForTerminal(manager, noHeartbeat);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->state, GeometryJobState::WorkerCrashed);
    EXPECT_NE(state->diagnostic.find("heartbeat"), std::string::npos);
    ASSERT_TRUE(manager.takeResult(noHeartbeat).has_value());
    EXPECT_TRUE(waitForNoJobDirectories(directory.path));
}

TEST(GeometryProcessBackendTest, cancellationTerminatesTheCompleteWorkerTree)
{
    TemporaryDirectory directory;
    HeartbeatSignal heartbeat;
    GeometryJobManager manager(1, 2);
    Internal::GeometryProcessBackendTestAccess::start(
        manager,
        GEOMETRY_PROCESS_TEST_WORKER_PATH,
        directory.path,
        Internal::GeometryProcessBackendOptions {}.startupHeartbeatTimeout,
        2s,
        [&heartbeat](const GeometryJobId, const GeometryJobProgress& progress) {
            heartbeat.publish(progress);
        });
    const auto id = manager.submit(request("Test.ChildHang"), archive());
    ASSERT_TRUE(heartbeat.wait(30s));
    const auto child = readChildPid(directory.path);
    ASSERT_TRUE(child.has_value());
    ASSERT_TRUE(processIsAlive(*child));
    ASSERT_TRUE(manager.cancel(id));
    const auto status = waitForTerminal(manager, id);
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->state, GeometryJobState::Cancelled);
    ASSERT_TRUE(manager.takeResult(id).has_value());
    EXPECT_TRUE(waitForDead(*child));
    EXPECT_TRUE(waitForNoJobDirectories(directory.path));
}

TEST(GeometryProcessBackendTest, cancellationOffersABoundedCooperativeExitFirst)
{
    TemporaryDirectory directory;
    HeartbeatSignal heartbeat;
    GeometryJobManager manager(1, 2);
    Internal::GeometryProcessBackendTestAccess::start(
        manager,
        GEOMETRY_PROCESS_TEST_WORKER_PATH,
        directory.path,
        Internal::GeometryProcessBackendOptions {}.startupHeartbeatTimeout,
        2s,
        [&heartbeat](const GeometryJobId, const GeometryJobProgress& progress) {
            heartbeat.publish(progress);
        });
    const auto id = manager.submit(request("Test.CooperativeCancel"), archive());
    // Only a running worker can exit cooperatively; its first heartbeat reports 0.1.
    ASSERT_TRUE(heartbeat.wait(30s));
    ASSERT_TRUE(manager.cancel(id));
    const auto status = waitForTerminal(manager, id);
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->state, GeometryJobState::Cancelled);
    EXPECT_NE(status->diagnostic.find("cooperatively"), std::string::npos);
    ASSERT_TRUE(manager.takeResult(id).has_value());
    EXPECT_TRUE(waitForNoJobDirectories(directory.path));
}

TEST(GeometryProcessBackendTest, cancellationDuringPreparationNeverStartsTheWorker)
{
    TemporaryDirectory directory;
    std::atomic_bool cancelled {false};
    GeometryJobManager manager(1, 2);
    Internal::GeometryProcessBackendTestAccess::startWithPreparedHook(
        manager,
        GEOMETRY_PROCESS_TEST_WORKER_PATH,
        directory.path,
        [&](const GeometryJobId id) { cancelled = manager.cancel(id); });
    const auto id = manager.submit(request("Test.CooperativeCancel"), archive());
    const auto status = waitForTerminal(manager, id);
    ASSERT_TRUE(status.has_value());
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(status->state, GeometryJobState::Cancelled);
    EXPECT_NE(status->diagnostic.find("before its worker started"), std::string::npos)
        << status->diagnostic;
    ASSERT_TRUE(manager.takeResult(id).has_value());
    EXPECT_TRUE(waitForNoJobDirectories(directory.path));
}

TEST(GeometryProcessBackendTest, missingTrustedWorkerFailsClosedWithoutLeak)
{
    TemporaryDirectory directory;
    GeometryJobManager manager(1, 1);
    Internal::GeometryProcessBackendTestAccess::start(
        manager, directory.path / "missing-FreeCADCmd", directory.path);
    const auto id = manager.submit(request("FreeCAD.Internal.GeometryProbe"), archive());
    const auto status = waitForTerminal(manager, id);
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->state, GeometryJobState::Failed);
    EXPECT_NE(status->diagnostic.find("missing"), std::string::npos);
    EXPECT_TRUE(waitForNoJobDirectories(directory.path));
}

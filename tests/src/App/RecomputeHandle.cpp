// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CollaborativeOperation.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentRecomputeCoordinator.h>
#include <App/FeatureTest.h>
#include <App/GenericIsolatedRecompute.h>
#include <App/Link.h>
#include <App/PropertyLinks.h>
#include <App/PropertyStandard.h>
#include <App/RecomputeHandle.h>
#include <App/Transactions.h>
#include <App/private/CollaborativeOperationRegistryInternal.h>
#include <App/private/DocumentP.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <App/private/RecomputeWaitBackoff.h>
#include <fastsignals/connection.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace App::Internal
{

/** Exposes the id of the document's currently open (but not yet committed)
 * undo transaction, purely so tests can assert fix 1's invariant that a live
 * transaction always carries the caller's booked id. Returns 0 when no
 * transaction is currently open. */
class NestedCommitBookingTestAccess
{
public:
    static int activeTransactionId(const App::Document& document) noexcept
    {
        return document.d->activeUndoTransaction ? document.d->activeUndoTransaction->getID()
                                                  : 0;
    }
};

}  // namespace App::Internal

namespace
{

using namespace std::chrono_literals;

TEST(RecomputeWaitBackoffTest, SleepsOnlyOnIdlePollsAndResetsAfterProgress)
{
    App::Internal::RecomputeWaitBackoff backoff;
    std::vector<std::pair<std::size_t, std::chrono::microseconds>> sleeps;
    const std::vector<bool> polls {true, true, false, false, false, false, false, false,
                                   true, true, false, false};
    for (std::size_t i = 0; i < polls.size(); ++i) {
        backoff.afterPoll(polls[i], [&](auto delay) { sleeps.emplace_back(i, delay); });
    }
    const std::vector<std::pair<std::size_t, std::chrono::microseconds>> expected {
        {2, 125us}, {3, 250us}, {4, 500us}, {5, 1000us}, {6, 2000us},
        {7, 2000us}, {10, 125us}, {11, 250us}};
    EXPECT_EQ(sleeps, expected);
}

constexpr std::string_view BlockingRecomputeOperationType =
    "FreeCAD.Tests.BlockingRecomputeHandle";

static_assert(std::is_same_v<App::DocumentRecomputeId, std::uint64_t>);
static_assert(!std::is_pointer_v<App::DocumentRecomputeId>);

class BlockingRecomputeState
{
public:
    bool block(const std::stop_token stopToken)
    {
        std::unique_lock lock(_mutex);
        _started = true;
        _changed.notify_all();
        return _changed.wait(lock, stopToken, [&] { return _released; });
    }

    bool waitUntilStarted(const std::chrono::milliseconds timeout = 2s)
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, tests::scaledTimeout(timeout), [&] { return _started; });
    }

    void release()
    {
        {
            std::lock_guard lock(_mutex);
            _released = true;
        }
        _changed.notify_all();
    }

private:
    std::mutex _mutex;
    std::condition_variable_any _changed;
    bool _started {false};
    bool _released {false};
};

class BlockingRecomputeStore
{
public:
    static void add(const std::string& token,
                    const std::shared_ptr<BlockingRecomputeState>& state)
    {
        std::lock_guard lock(Mutex);
        States[token] = state;
    }

    static void remove(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        States.erase(token);
    }

    static std::shared_ptr<BlockingRecomputeState> get(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        const auto found = States.find(token);
        return found == States.end() ? nullptr : found->second.lock();
    }

private:
    static inline std::mutex Mutex;
    static inline std::map<std::string, std::weak_ptr<BlockingRecomputeState>> States;
};

class NoopRecomputeOperation final: public App::CollaborativeOperation
{
public:
    std::string_view typeId() const noexcept override
    {
        return BlockingRecomputeOperationType;
    }

    void apply(App::Document&) const override
    {}

    App::CollaborativePostconditionResult checkPostcondition(
        const App::Document&) const override
    {
        return {true, {}};
    }
};

void ensureBlockingRecomputeAdapterRegistered()
{
    static std::once_flag registered;
    std::call_once(registered, [] {
        static_cast<void>(App::Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(BlockingRecomputeOperationType),
            [](const App::Document&,
               const App::CollaborativeOperationIntent& intent) {
                if (intent.arguments.size() != 1 || !intent.arguments.contains("token")) {
                    throw std::invalid_argument("invalid blocking recompute intent");
                }
                auto state = BlockingRecomputeStore::get(intent.arguments.at("token"));
                if (!state) {
                    throw std::invalid_argument("unknown blocking recompute state");
                }
                App::CollaborativeOperationPreparation::DetachedTask task =
                    [state = std::move(state)](const std::stop_token stopToken) {
                        if (!state->block(stopToken)) {
                            throw std::runtime_error("blocking recompute was cancelled");
                        }
                        return std::make_unique<const NoopRecomputeOperation>();
                    };
                return App::CollaborativeOperationPreparation {
                    {},
                    {},
                    {},
                    std::move(task),
                    App::PreparationPolicy::DetachedInProcess};
            }));
    });
}

class RecomputeHandleTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        ensureBlockingRecomputeAdapterRegistered();
    }

    void SetUp() override
    {
        _documentName = App::GetApplication().getUniqueDocumentName("recomputeHandle");
        _document = App::GetApplication().newDocument(
            _documentName.c_str(), "Recompute handle test");
        ASSERT_NE(_document, nullptr);
        _blockingToken = _documentName + "-blocking";
        _blocking = std::make_shared<BlockingRecomputeState>();
        BlockingRecomputeStore::add(_blockingToken, _blocking);
    }

    void TearDown() override
    {
        if (_blocking) {
            _blocking->release();
        }
        if (!_blockingToken.empty()) {
            BlockingRecomputeStore::remove(_blockingToken);
        }
        if (_document
            && App::GetApplication().getDocument(_documentName.c_str()) == _document) {
            App::GetApplication().closeDocument(_documentName.c_str());
        }
        if (!_savePath.empty()) {
            std::error_code ignored;
            std::filesystem::remove(_savePath, ignored);
        }
        if (!_dependencyPath.empty()) {
            std::error_code ignored;
            std::filesystem::remove(_dependencyPath, ignored);
        }
    }

    std::unique_ptr<App::RecomputeHandle> blockingHandle()
    {
        App::DocumentRecomputeFeatureRequest feature;
        feature.featureId = "blocking-probe";
        feature.operationId = "blocking-recompute-handle";
        feature.intent.operationType = std::string(BlockingRecomputeOperationType);
        feature.intent.arguments = {{"token", _blockingToken}};
        feature.provenance = "native recompute handle cancellation test";

        App::DocumentRecomputeRequest request;
        request.features.push_back(std::move(feature));
        const auto id = _document->recomputeCoordinator().submit(std::move(request));
        return std::make_unique<App::RecomputeHandle>(*_document, id);
    }

    std::string _documentName;
    std::string _blockingToken;
    App::Document* _document {nullptr};
    std::shared_ptr<BlockingRecomputeState> _blocking;
    std::filesystem::path _savePath;
    std::filesystem::path _dependencyPath;
};

std::string readFileBytes(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_F(RecomputeHandleTest, asyncFacadeCommitsThroughTheProductionFreeCADCmdBackend)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("AsyncProcessColumn");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("E");
    ASSERT_EQ(feature->Value.getValue(), 0);

    auto handle = _document->recomputeAsync({feature});
    ASSERT_NE(handle, nullptr);
    EXPECT_GT(handle->id(), 0U);

    const auto snapshot = handle->wait(tests::scaledTimeout(30s));
    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(snapshot.id, handle->id());
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed)
        << snapshot.diagnostic;
    EXPECT_EQ(snapshot.completedFeatures, 1U);
    EXPECT_EQ(snapshot.failedFeatures, 0U);
    EXPECT_EQ(snapshot.totalFeatures, 1U);
    EXPECT_DOUBLE_EQ(snapshot.progress, 1.0);
    ASSERT_EQ(snapshot.features.size(), 1U);
    EXPECT_EQ(snapshot.features.front().featureId, feature->getNameInDocument());
    EXPECT_EQ(snapshot.features.front().state,
              App::DocumentRecomputeFeatureState::Committed);
    EXPECT_EQ(feature->Value.getValue(), 4);
    EXPECT_FALSE(feature->mustRecompute());
    EXPECT_TRUE(feature->isValid());
}

TEST_F(RecomputeHandleTest,
       ownerThreadVenueDeclaresItselfWhileTheIsolatedVenueKeepsAShortWaitBounded)
{
    auto* feature = _document->addObject<App::FeatureTest>("VenueProbe");
    ASSERT_NE(feature, nullptr);
    feature->touch();

    // Default venue. The plan says up front that this node's execute() runs
    // live on whichever thread polls the handle, and nothing runs until one
    // does: the count staying at zero across the submit is what distinguishes
    // owner-thread execution from work already dispatched elsewhere.
    auto owner = _document->recomputeAsync({feature});
    EXPECT_EQ(feature->ExecCount.getValue(), 0)
        << "owner-thread work must not begin before the handle is polled";
    const auto declared = owner->wait(tests::scaledTimeout(120s));
    ASSERT_TRUE(declared.terminal()) << declared.diagnostic;
    ASSERT_EQ(declared.features.size(), 1U);
    EXPECT_TRUE(declared.features.front().ownerThreadExecution);
    EXPECT_EQ(declared.ownerThreadFeatures, 1U);
    EXPECT_EQ(feature->ExecCount.getValue(), 1);  // ran on the polling thread

    // Isolated venue. The same worker-capable feature does not run here: a
    // zero timeout comes back with the node still running and ExecCount
    // untouched, which is only possible if execute() happened elsewhere.
    feature->touch();
    auto isolated = _document->recomputeAsync(
        {feature}, false, 0, App::RecomputeVenue::Isolated);
    const auto started = std::chrono::steady_clock::now();
    const auto pending = isolated->wait(0ms);
    EXPECT_LT(std::chrono::steady_clock::now() - started, 500ms);
    ASSERT_EQ(pending.features.size(), 1U);
    EXPECT_FALSE(pending.features.front().ownerThreadExecution);
    EXPECT_EQ(pending.ownerThreadFeatures, 0U);
    EXPECT_FALSE(pending.terminal());
    EXPECT_EQ(feature->ExecCount.getValue(), 1);

    const auto done = isolated->wait(tests::scaledTimeout(120s));
    ASSERT_TRUE(done.terminal()) << done.diagnostic;
    EXPECT_EQ(done.state, App::DocumentRecomputeState::Completed) << done.diagnostic;
    EXPECT_EQ(feature->ExecCount.getValue(), 2);  // came back from the worker
}

TEST_F(RecomputeHandleTest, isolatedVenueStillFallsBackForAnUnoptedFeature)
{
    auto* blocker = _document->addObject<App::FeatureTestAsyncBlocker>("Unopted");
    ASSERT_NE(blocker, nullptr);
    ASSERT_FALSE(blocker->canRecomputeOnWorker());
    blocker->touch();
    App::FeatureTestAsyncBlocker::resetBlocker();
    App::FeatureTestAsyncBlocker::releaseBlocker();

    auto handle = _document->recomputeAsync(
        {blocker}, false, 0, App::RecomputeVenue::Isolated);
    const auto snapshot = handle->wait(tests::scaledTimeout(60s));
    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    // Asked for isolated, got the owner thread, and said so.
    ASSERT_EQ(snapshot.features.size(), 1U);
    EXPECT_TRUE(snapshot.features.front().ownerThreadExecution);
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed)
        << snapshot.diagnostic;
    EXPECT_FALSE(blocker->mustRecompute());
}

TEST_F(RecomputeHandleTest,
       fullDocumentFacadeDoesNotMakeIndependentSiblingCommitsStale)
{
    auto* first = _document->addObject<App::FeatureTest>("IndependentFirst");
    auto* second = _document->addObject<App::FeatureTest>("IndependentSecond");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    first->touch();
    second->touch();

    auto handle = _document->recomputeAsync();
    ASSERT_NE(handle, nullptr);
    const auto snapshot = handle->wait(tests::scaledTimeout(60s));

    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed)
        << snapshot.diagnostic;
    EXPECT_EQ(snapshot.completedFeatures, 2U);
    EXPECT_EQ(snapshot.failedFeatures, 0U);
    EXPECT_EQ(snapshot.totalFeatures, 2U);
    EXPECT_FALSE(first->mustRecompute());
    EXPECT_FALSE(second->mustRecompute());
    EXPECT_TRUE(first->isValid());
    EXPECT_TRUE(second->isValid());
}

TEST_F(RecomputeHandleTest,
       fullDocumentFacadeDoesNotExecuteTouchedNoRecomputeStorageObject)
{
    auto* executable = _document->addObject<App::FeatureTest>("ExecutableFeature");
    auto* storage = _document->addObject<App::DocumentObject>("NoRecomputeStorage");
    ASSERT_NE(executable, nullptr);
    ASSERT_NE(storage, nullptr);
    auto* value = dynamic_cast<App::PropertyInteger*>(storage->addDynamicProperty(
        "App::PropertyInteger", "Value", "Data", "", App::Prop_NoRecompute));
    ASSERT_NE(value, nullptr);
    value->setValue(7);
    executable->touch();

    ASSERT_TRUE(storage->isTouched());
    ASSERT_EQ(storage->mustRecompute(), 0);
    auto handle = _document->recomputeAsync();
    ASSERT_NE(handle, nullptr);
    const auto snapshot = handle->wait(tests::scaledTimeout(30s));

    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed)
        << snapshot.diagnostic;
    EXPECT_EQ(snapshot.completedFeatures, 2U);
    EXPECT_EQ(snapshot.failedFeatures, 0U);
    EXPECT_EQ(snapshot.totalFeatures, 2U);
    ASSERT_EQ(snapshot.features.size(), 2U);
    const auto storageResult = std::ranges::find(
        snapshot.features,
        std::string(storage->getNameInDocument()),
        &App::DocumentRecomputeFeatureSnapshot::featureId);
    ASSERT_NE(storageResult, snapshot.features.end());
    EXPECT_EQ(storageResult->state, App::DocumentRecomputeFeatureState::Committed);
    EXPECT_EQ(value->getValue(), 7);
    EXPECT_FALSE(storage->isTouched());
    EXPECT_EQ(storage->mustRecompute(), 0);
}

TEST_F(RecomputeHandleTest, standaloneSyncAndAsyncFacadesDoNotCreateUserUndoEntries)
{
    auto* feature = _document->addObject<App::FeatureTest>("UndoNeutralFeature");
    ASSERT_NE(feature, nullptr);
    feature->Label.setValue("Before redo sentinel");
    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    _document->openTransaction("standalone recompute redo sentinel");
    feature->Label.setValue("After redo sentinel");
    _document->commitTransaction();
    ASSERT_EQ(_document->getAvailableUndos(), 1);
    ASSERT_TRUE(_document->undo());
    ASSERT_STREQ(feature->Label.getValue(), "Before redo sentinel");

    feature->touch();
    const auto undosBefore = _document->getAvailableUndos();
    const auto redosBefore = _document->getAvailableRedos();
    const auto redoNamesBefore = _document->getAvailableRedoNames();
    ASSERT_EQ(undosBefore, 0);
    ASSERT_EQ(redosBefore, 1);
    ASSERT_EQ(redoNamesBefore.size(), 1U);
    ASSERT_EQ(redoNamesBefore.front(), "standalone recompute redo sentinel");

    bool syncHasError = true;
    EXPECT_EQ(_document->recompute({feature}, false, &syncHasError), 1);
    EXPECT_FALSE(syncHasError);
    EXPECT_EQ(feature->ExecCount.getValue(), 1);
    EXPECT_EQ(feature->ExecResult.getStrValue(), "Exec");
    EXPECT_FALSE(feature->mustRecompute());
    EXPECT_TRUE(feature->isValid());
    EXPECT_EQ(_document->getAvailableUndos(), undosBefore);
    EXPECT_EQ(_document->getAvailableRedos(), redosBefore);
    EXPECT_EQ(_document->getAvailableRedoNames(), redoNamesBefore);

    feature->touch();
    ASSERT_EQ(_document->getAvailableRedos(), redosBefore);
    ASSERT_EQ(_document->getAvailableRedoNames(), redoNamesBefore);
    auto handle = _document->recomputeAsync({feature});
    ASSERT_NE(handle, nullptr);
    const auto snapshot = handle->wait(tests::scaledTimeout(30s));
    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed)
        << snapshot.diagnostic;
    EXPECT_EQ(snapshot.completedFeatures, 1U);
    EXPECT_EQ(snapshot.failedFeatures, 0U);
    EXPECT_EQ(feature->ExecCount.getValue(), 2);
    EXPECT_EQ(feature->ExecResult.getStrValue(), "Exec");
    EXPECT_FALSE(feature->mustRecompute());
    EXPECT_TRUE(feature->isValid());
    EXPECT_EQ(_document->getAvailableUndos(), undosBefore);
    EXPECT_EQ(_document->getAvailableRedos(), redosBefore);
    EXPECT_EQ(_document->getAvailableRedoNames(), redoNamesBefore);

    ASSERT_TRUE(_document->redo());
    EXPECT_STREQ(feature->Label.getValue(), "After redo sentinel");
}

TEST_F(RecomputeHandleTest, zeroTimeoutObservesNonterminalWorkAndCancellationTerminates)
{
    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto started = std::chrono::steady_clock::now();
    const auto pending = handle->wait(0ms);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_LT(elapsed, 250ms);
    EXPECT_EQ(pending.id, handle->id());
    EXPECT_FALSE(pending.terminal());
    EXPECT_EQ(pending.state, App::DocumentRecomputeState::Running);
    EXPECT_LT(pending.progress, 1.0);
    EXPECT_FALSE(handle->poll());

    ASSERT_TRUE(handle->cancel("native handle cancellation"));
    const auto cancelled = handle->wait(tests::scaledTimeout(3s));
    EXPECT_TRUE(cancelled.terminal()) << cancelled.diagnostic;
    EXPECT_EQ(cancelled.state, App::DocumentRecomputeState::Cancelled);
    EXPECT_EQ(cancelled.diagnostic, "native handle cancellation");
    EXPECT_TRUE(handle->poll());
    EXPECT_FALSE(handle->cancel("already terminal"));
}

TEST_F(RecomputeHandleTest, concurrentLongWaitDoesNotExtendShorterWaitTimeout)
{
    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());

    std::jthread longWaiter([&] {
        static_cast<void>(handle->wait(tests::scaledTimeout(5s)));
    });
    // Let the long waiter occupy the owner with a wait round.
    std::this_thread::sleep_for(tests::scaledTimeout(100ms));

    std::mutex mutex;
    std::condition_variable changed;
    bool shortReturned {false};
    App::DocumentRecomputeSnapshot shortSnapshot;
    std::jthread shortWaiter([&] {
        const auto snapshot = handle->wait(tests::scaledTimeout(50ms));
        {
            std::lock_guard lock(mutex);
            shortSnapshot = snapshot;
            shortReturned = true;
        }
        changed.notify_all();
    });
    bool returnedWithinBudget = false;
    {
        std::unique_lock lock(mutex);
        returnedWithinBudget = changed.wait_for(
            lock, tests::scaledTimeout(400ms), [&] { return shortReturned; });
    }

    _blocking->release();
    longWaiter.join();
    shortWaiter.join();

    EXPECT_TRUE(returnedWithinBudget)
        << "the short wait was held behind the long waiter's timeout";
    EXPECT_FALSE(shortSnapshot.terminal());
}

TEST_F(RecomputeHandleTest, waitReportsClosedSnapshotAfterCoordinatorEvictsPlan)
{
    const auto id = _document->recomputeCoordinator().submit({});
    App::RecomputeHandle handle(*_document, id);
    for (int attempt = 0;
         attempt < 256 && _document->recomputeCoordinator().status(id).has_value();
         ++attempt) {
        static_cast<void>(_document->recomputeCoordinator().submit({}));
    }
    ASSERT_FALSE(_document->recomputeCoordinator().status(id).has_value());

    const auto snapshot = handle.wait(0ms);
    EXPECT_EQ(snapshot.id, id);
    EXPECT_TRUE(snapshot.terminal());
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Cancelled);
    EXPECT_EQ(snapshot.diagnostic, "recompute document is no longer live");
}

TEST_F(RecomputeHandleTest, canonicalSaveRefusesActiveRecomputeWithoutReplacingTheFile)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("PendingSaveFeature");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("E");
    auto initialRecompute = _document->recomputeAsync({feature});
    ASSERT_EQ(initialRecompute->wait(tests::scaledTimeout(30s)).state,
              App::DocumentRecomputeState::Completed);

    _savePath = std::filesystem::temp_directory_path()
        / (_documentName + "-pending-save.FCStd");
    const auto firstSave = _document->saveAsWithOutcome(_savePath.string().c_str());
    ASSERT_EQ(firstSave.disposition, App::DocumentSaveDisposition::Written);
    const auto canonicalBytes = readFileBytes(_savePath);
    ASSERT_FALSE(canonicalBytes.empty());

    feature->Label.setValue("unsaved while recompute is active");
    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto pendingSave = _document->saveWithOutcome();
    EXPECT_EQ(pendingSave.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(pendingSave.errorCode, "RECOMPUTE_PENDING");
    EXPECT_NE(pendingSave.message.find(_documentName), std::string::npos);
    EXPECT_FALSE(pendingSave.fileWritten);
    EXPECT_FALSE(pendingSave.lastCanonicalSaveFailed);
    EXPECT_EQ(readFileBytes(_savePath), canonicalBytes);

    _blocking->release();
    const auto completed = handle->wait(tests::scaledTimeout(3s));
    ASSERT_EQ(completed.state, App::DocumentRecomputeState::Completed)
        << completed.diagnostic;

    const auto written = _document->saveWithOutcome();
    EXPECT_EQ(written.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(written.fileWritten);
    EXPECT_NE(readFileBytes(_savePath), canonicalBytes);

    const auto unchanged = _document->saveWithOutcome();
    EXPECT_EQ(unchanged.disposition, App::DocumentSaveDisposition::Unchanged);
    EXPECT_FALSE(unchanged.fileWritten);
}

TEST_F(RecomputeHandleTest, terminalCancelledRecomputeDoesNotBrickCanonicalSave)
{
    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());
    ASSERT_TRUE(handle->cancel("terminal cancellation before save"));
    const auto cancelled = handle->wait(tests::scaledTimeout(3s));
    ASSERT_EQ(cancelled.state, App::DocumentRecomputeState::Cancelled)
        << cancelled.diagnostic;
    ASSERT_TRUE(_document->recomputeCoordinator().hasUnresolvedWork());
    ASSERT_FALSE(_document->mustExecute());
    ASSERT_TRUE(_document->getMutationReadiness().ready);

    _savePath = std::filesystem::temp_directory_path()
        / (_documentName + "-after-cancel.FCStd");
    const auto outcome = _document->saveAsWithOutcome(_savePath.string().c_str());

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written)
        << outcome.message;
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(std::filesystem::exists(_savePath));
}

TEST_F(RecomputeHandleTest, ordinaryTouchedDocumentWithoutCoordinatorWorkCanBeSaved)
{
    auto* feature = _document->addObject<App::FeatureTest>("UnsavedFeature");
    ASSERT_NE(feature, nullptr);
    feature->touch();
    ASSERT_TRUE(_document->mustExecute());
    ASSERT_FALSE(_document->recomputeCoordinator().hasUnresolvedWork());

    _savePath = std::filesystem::temp_directory_path()
        / (_documentName + "-ordinary-touched.FCStd");
    const auto outcome = _document->saveAsWithOutcome(_savePath.string().c_str());

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written)
        << outcome.message;
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(std::filesystem::exists(_savePath));
}

TEST_F(RecomputeHandleTest, activeRecomputeInUnrelatedDocumentDoesNotBlockTargetSave)
{
    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const std::string targetName =
        App::GetApplication().getUniqueDocumentName("independentSaveTarget");
    auto* target = App::GetApplication().newDocument(targetName.c_str(),
                                                      "Independent save target");
    ASSERT_NE(target, nullptr);
    _savePath = std::filesystem::temp_directory_path()
        / (targetName + "-while-unrelated-recompute.FCStd");

    const auto outcome = target->saveAsWithOutcome(_savePath.string().c_str());
    const bool closed = App::GetApplication().closeDocument(targetName.c_str());

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written)
        << outcome.message;
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(std::filesystem::exists(_savePath));
    EXPECT_TRUE(closed);

    ASSERT_TRUE(handle->cancel("unrelated save regression complete"));
    EXPECT_EQ(handle->wait(tests::scaledTimeout(3s)).state, App::DocumentRecomputeState::Cancelled);
}

TEST_F(RecomputeHandleTest, saveAdmitsPersistentDependenciesBeforeInspectingThem)
{
    auto* source = _document->addObject<App::FeatureTest>("ExternalSource");
    ASSERT_NE(source, nullptr);
    _dependencyPath = std::filesystem::temp_directory_path()
        / (_documentName + "-admission-source.FCStd");
    ASSERT_EQ(_document->saveAsWithOutcome(_dependencyPath.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    const std::string targetName =
        App::GetApplication().getUniqueDocumentName("admissionSaveTarget");
    auto* target = App::GetApplication().newDocument(targetName.c_str(), "Admission target");
    ASSERT_NE(target, nullptr);
    struct CloseTarget
    {
        const std::string& name;
        App::Document* document;
        ~CloseTarget()
        {
            if (App::GetApplication().getDocument(name.c_str()) == document) {
                App::GetApplication().closeDocument(name.c_str());
            }
        }
    } closeTarget {targetName, target};
    auto* consumer = target->addObject<App::FeatureTest>("Consumer");
    ASSERT_NE(consumer, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "ExternalSource"));
    ASSERT_NE(link, nullptr);
    _savePath = std::filesystem::temp_directory_path() / (targetName + ".FCStd");

    struct ScopedSeal
    {
        std::shared_ptr<App::Internal::CollaborationServiceLifetimeGate> gate;
        bool wasSealed;
        explicit ScopedSeal(std::shared_ptr<App::Internal::CollaborationServiceLifetimeGate> value)
            : gate(std::move(value))
        {
            std::lock_guard lock(gate->mutex);
            wasSealed = gate->sealed;
            gate->sealed = true;
        }
        ~ScopedSeal()
        {
            std::lock_guard lock(gate->mutex);
            gate->sealed = wasSealed;
            gate->changed.notify_all();
        }
    };
    const auto gate = App::propertyLinkLifetimeGate(_document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    {
        const ScopedSeal seal(gate);
        const auto unrelated = target->saveAsWithOutcome(_savePath.string().c_str());
        EXPECT_EQ(unrelated.disposition, App::DocumentSaveDisposition::Written)
            << unrelated.message;
    }
    ASSERT_NO_THROW(link->setValue(source));
    const auto canonicalBytes = readFileBytes(_savePath);
    ASSERT_FALSE(canonicalBytes.empty());
    {
        const ScopedSeal seal(gate);
        const auto refused = target->saveWithOutcome();
        EXPECT_EQ(refused.disposition, App::DocumentSaveDisposition::Failed);
        EXPECT_EQ(refused.errorCode, "DEPENDENCY_UNAVAILABLE");
        EXPECT_FALSE(refused.fileWritten);
        EXPECT_FALSE(refused.lastCanonicalSaveFailed);
        EXPECT_EQ(readFileBytes(_savePath), canonicalBytes);
    }
    const auto retried = target->saveWithOutcome();
    EXPECT_EQ(retried.disposition, App::DocumentSaveDisposition::Written) << retried.message;
    EXPECT_TRUE(retried.fileWritten);
    EXPECT_TRUE(App::GetApplication().closeDocument(targetName.c_str()));
}

TEST_F(RecomputeHandleTest,
       activeRecomputeInPersistentExternalDependencyBlocksTargetSave)
{
    auto* source = _document->addObject<App::FeatureTest>("ExternalSource");
    ASSERT_NE(source, nullptr);
    _dependencyPath = std::filesystem::temp_directory_path()
        / (_documentName + "-external-source.FCStd");
    ASSERT_NO_THROW({
        const auto sourceSave =
            _document->saveAsWithOutcome(_dependencyPath.string().c_str());
        ASSERT_EQ(sourceSave.disposition, App::DocumentSaveDisposition::Written)
            << sourceSave.message;
    });

    const std::string targetName =
        App::GetApplication().getUniqueDocumentName("dependentSaveTarget");
    auto* target = App::GetApplication().newDocument(targetName.c_str(),
                                                      "Dependent save target");
    ASSERT_NE(target, nullptr);
    auto* consumer = target->addObject<App::FeatureTest>("Consumer");
    ASSERT_NE(consumer, nullptr);
    auto* externalLink = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "ExternalSource"));
    ASSERT_NE(externalLink, nullptr);
    _savePath = std::filesystem::temp_directory_path()
        / (targetName + "-while-dependency-recomputes.FCStd");
    const auto targetSave = target->saveAsWithOutcome(_savePath.string().c_str());
    ASSERT_EQ(targetSave.disposition, App::DocumentSaveDisposition::Written)
        << targetSave.message;
    const auto canonicalBytes = readFileBytes(_savePath);
    ASSERT_FALSE(canonicalBytes.empty());
    ASSERT_NO_THROW(externalLink->setValue(source));
    std::vector<App::Document*> dependencies;
    ASSERT_NO_THROW(dependencies = target->getDependentDocuments(false));
    ASSERT_NE(std::ranges::find(dependencies, _document), dependencies.end());

    auto handle = blockingHandle();
    ASSERT_TRUE(_blocking->waitUntilStarted());

    const auto outcome = target->saveWithOutcome();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(outcome.errorCode, "RECOMPUTE_PENDING");
    EXPECT_NE(outcome.message.find(targetName), std::string::npos);
    EXPECT_NE(outcome.message.find(_documentName), std::string::npos);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_EQ(readFileBytes(_savePath), canonicalBytes);

    ASSERT_TRUE(handle->cancel("dependent save regression complete"));
    EXPECT_EQ(handle->wait(tests::scaledTimeout(3s)).state, App::DocumentRecomputeState::Cancelled);
    EXPECT_TRUE(App::GetApplication().closeDocument(targetName.c_str()));
}

TEST_F(RecomputeHandleTest, documentCloseLeavesAStablePointerFreeTerminalSnapshot)
{
    const auto id = _document->recomputeCoordinator().submit({});
    auto handle = std::make_unique<App::RecomputeHandle>(*_document, id);
    const auto beforeClose = handle->status();
    ASSERT_TRUE(beforeClose.terminal());
    ASSERT_EQ(beforeClose.state, App::DocumentRecomputeState::Completed);
    ASSERT_EQ(beforeClose.id, id);

    ASSERT_TRUE(App::GetApplication().closeDocument(_documentName.c_str()));
    _document = nullptr;

    const auto afterClose = handle->status();
    EXPECT_EQ(afterClose.id, id);
    EXPECT_TRUE(afterClose.terminal());
    EXPECT_EQ(afterClose.state, App::DocumentRecomputeState::Cancelled);
    EXPECT_EQ(afterClose.diagnostic, "recompute document is no longer live");
    EXPECT_TRUE(handle->poll());
    EXPECT_FALSE(handle->cancel("closed document"));
}

TEST_F(RecomputeHandleTest, partialRecomputeDropsAnInputDeletedDuringFinalization)
{
    auto* input = _document->addObject<App::FeatureTest>("RemovedInput");
    ASSERT_NE(input, nullptr);
    input->touch();

    int finalizations = 0;
    bool replaced = false;
    fastsignals::scoped_connection connection = _document->signalRecomputed.connect(
        [this, &finalizations, &replaced](const App::Document&,
                                          const std::vector<App::DocumentObject*>&) {
            ++finalizations;
            if (replaced) {
                return;
            }
            replaced = true;
            // The compatibility facade must not keep using the caller's raw
            // pointer after this removal. The replacement has its own
            // identity and must not be mistaken for the requested input.
            _document->removeObject("RemovedInput");
            auto* replacement = _document->addObject<App::FeatureTest>("ReplacementInput");
            ASSERT_NE(replacement, nullptr);
            replacement->touch();
        });

    bool hasError = true;
    const int recomputed = _document->recompute({input}, false, &hasError);

    EXPECT_FALSE(hasError);
    EXPECT_EQ(recomputed, 1);
    EXPECT_EQ(finalizations, 1) << "a deleted input must not drive a second pass";
    EXPECT_EQ(_document->getObject("RemovedInput"), nullptr);
    auto* replacement = dynamic_cast<App::FeatureTest*>(
        _document->getObject("ReplacementInput"));
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->ExecCount.getValue(), 0)
        << "a replacement object is not the requested input";
}

TEST_F(RecomputeHandleTest, partialRecomputeResolvesLiveInputsForTheSecondPass)
{
    auto* first = _document->addObject<App::FeatureTest>("LiveFirst");
    auto* second = _document->addObject<App::FeatureTest>("LiveSecond");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    first->touch();
    second->touch();

    bool touchedForSecondPass = false;
    std::string retouched;
    fastsignals::scoped_connection connection = _document->signalRecomputedObject.connect(
        [&](const App::DocumentObject& object) {
            if (touchedForSecondPass) {
                return;
            }
            touchedForSecondPass = true;
            // Re-touch the other requested input after the plan committed so
            // the facade has to run its second pass over the surviving inputs.
            const bool objectIsFirst =
                object.getNameInDocument() == std::string("LiveFirst");
            auto* other = objectIsFirst ? second : first;
            retouched = other->getNameInDocument();
            other->touch();
        });

    bool hasError = true;
    const int recomputed = _document->recompute({first, second}, false, &hasError);

    ASSERT_FALSE(retouched.empty());
    const bool firstRetouched = retouched == "LiveFirst";
    EXPECT_FALSE(hasError);
    EXPECT_EQ(first->ExecCount.getValue(), firstRetouched ? 2 : 1);
    EXPECT_EQ(second->ExecCount.getValue(), firstRetouched ? 1 : 2);
    EXPECT_EQ(recomputed, 3);
    EXPECT_FALSE(first->isTouched());
    EXPECT_FALSE(second->isTouched());
}

TEST_F(RecomputeHandleTest, partialRecomputeSkipsNullAndForeignInputs)
{
    const std::string foreignName =
        App::GetApplication().getUniqueDocumentName("foreignRecomputeInput");
    auto* foreignDocument =
        App::GetApplication().newDocument(foreignName.c_str(), "Foreign recompute input");
    ASSERT_NE(foreignDocument, nullptr);
    auto* foreign = foreignDocument->addObject<App::FeatureTest>("ForeignInput");
    ASSERT_NE(foreign, nullptr);
    foreign->touch();

    auto* local = _document->addObject<App::FeatureTest>("LocalInput");
    ASSERT_NE(local, nullptr);
    local->touch();

    bool hasError = true;
    const int recomputed = _document->recompute({nullptr, foreign, local}, false, &hasError);
    const int foreignExecutions = foreign->ExecCount.getValue();
    const bool closed = App::GetApplication().closeDocument(foreignName.c_str());

    EXPECT_FALSE(hasError);
    EXPECT_EQ(recomputed, 1);
    EXPECT_EQ(local->ExecCount.getValue(), 1);
    EXPECT_EQ(foreignExecutions, 0);
    EXPECT_TRUE(closed);
}

TEST_F(RecomputeHandleTest, syncRecomputeInsideACallerTransactionUndoesItsDerivedOutput)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("NestedRecomputeColumn");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("B");
    ASSERT_EQ(_document->recompute({feature}), 1);
    const int valueForB = feature->Value.getValue();

    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    _document->openTransaction("edit column");
    feature->Column.setValue("E");
    // The recompute below runs a nested commit inside this still-open caller
    // transaction, so its Value write must fold into the caller's undo step
    // rather than land in a transaction of its own that gets discarded.
    ASSERT_EQ(_document->recompute({feature}), 1);
    _document->commitTransaction();
    ASSERT_EQ(_document->getAvailableUndos(), 1);

    ASSERT_TRUE(_document->undo());
    EXPECT_STREQ(feature->Column.getValue(), "B");
    EXPECT_EQ(feature->Value.getValue(), valueForB);

    ASSERT_TRUE(_document->redo());
    EXPECT_STREQ(feature->Column.getValue(), "E");
}

TEST_F(RecomputeHandleTest, bookingOnlyTransactionAdoptsTheRecomputesUndoStepOnAbort)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("BookingOnlyAbortColumn");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("B");
    ASSERT_EQ(_document->recompute({feature}), 1);
    const int valueForB = feature->Value.getValue();

    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    // Changing the input before opening a transaction leaves the write
    // untracked, so the transaction below only ever gets a booking, never a
    // live App::Transaction, until the recompute's own nested commit opens
    // one.
    feature->Column.setValue("E");
    const int booked = _document->openTransaction("booking only recompute (abort)");
    ASSERT_GT(booked, 0);
    ASSERT_EQ(_document->getBookedTransactionID(), booked);
    ASSERT_EQ(App::Internal::NestedCommitBookingTestAccess::activeTransactionId(*_document), 0);

    // The recompute below opens its own nested transaction because the
    // caller only has a booking: parkTransactionForNestedCommit() has
    // nothing to park but the booking, so the nested transaction must be
    // minted under `booked` and adopted as the caller's own.
    ASSERT_EQ(_document->recompute({feature}), 1);

    EXPECT_EQ(_document->getBookedTransactionID(), booked);
    EXPECT_EQ(App::Internal::NestedCommitBookingTestAccess::activeTransactionId(*_document),
              booked);

    _document->abortTransaction();
    EXPECT_EQ(feature->Value.getValue(), valueForB);
    EXPECT_EQ(_document->getAvailableUndos(), 0);
}

TEST_F(RecomputeHandleTest, bookingOnlyTransactionAdoptsTheRecomputesUndoStepOnCommit)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("BookingOnlyCommitColumn");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("B");
    ASSERT_EQ(_document->recompute({feature}), 1);
    const int valueForB = feature->Value.getValue();

    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    feature->Column.setValue("E");
    const int booked = _document->openTransaction("booking only recompute (commit)");
    ASSERT_GT(booked, 0);
    ASSERT_EQ(_document->getBookedTransactionID(), booked);

    ASSERT_EQ(_document->recompute({feature}), 1);

    EXPECT_EQ(_document->getBookedTransactionID(), booked);
    EXPECT_EQ(App::Internal::NestedCommitBookingTestAccess::activeTransactionId(*_document),
              booked);

    _document->commitTransaction();
    ASSERT_EQ(_document->getAvailableUndos(), 1);

    ASSERT_TRUE(_document->undo(booked));
    EXPECT_EQ(feature->Value.getValue(), valueForB);
}

TEST_F(RecomputeHandleTest, emptyRecomputeInsideABookingOnlyTransactionRecordsNoUndo)
{
    auto* storage = _document->addObject<App::DocumentObject>("BookingOnlyEmptyStorage");
    ASSERT_NE(storage, nullptr);
    auto* value = dynamic_cast<App::PropertyInteger*>(storage->addDynamicProperty(
        "App::PropertyInteger", "Value", "Data", "", App::Prop_NoRecompute));
    ASSERT_NE(value, nullptr);
    // Untracked: no transaction is open yet, so this write is not undoable
    // and merely leaves `storage` touched without recording anything.
    value->setValue(7);
    ASSERT_TRUE(storage->isTouched());
    ASSERT_EQ(storage->mustRecompute(), 0);

    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    const int booked = _document->openTransaction("booking only, nothing to record");
    ASSERT_GT(booked, 0);
    ASSERT_EQ(_document->getBookedTransactionID(), booked);
    ASSERT_EQ(App::Internal::NestedCommitBookingTestAccess::activeTransactionId(*_document), 0);

    // A Prop_NoRecompute-only change touches an object without ever calling
    // execute() on it (see
    // fullDocumentFacadeDoesNotExecuteTouchedNoRecomputeStorageObject above),
    // so the recompute below settles it through a nested commit that records
    // no properties at all. Fix 1(ii)'s empty-transaction retirement must
    // leave the caller with the bare booking rather than an empty undo entry.
    EXPECT_EQ(_document->recompute(), 0);

    EXPECT_EQ(_document->getBookedTransactionID(), booked);
    EXPECT_EQ(App::Internal::NestedCommitBookingTestAccess::activeTransactionId(*_document), 0);

    _document->commitTransaction();
    EXPECT_EQ(_document->getAvailableUndos(), 0);
}

TEST_F(RecomputeHandleTest, mergingANestedRemovalIntoAChangeRecordDoesNotLeakTheObject)
{
    auto* object = _document->addObject<App::FeatureTest>("NestedRemovalTarget");
    ASSERT_NE(object, nullptr);
    const std::string objectName = object->getNameInDocument();
    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    const int booked = _document->openTransaction("edit then nested removal");
    ASSERT_GT(booked, 0);
    object->Label.setValue("edited before nested removal");
    // The caller's transaction now holds a Chn record for `object`.

    // Simulate a recompute's nested commit removing the object the caller
    // just edited: park the caller's transaction, do the removal in a
    // transaction of its own, and fold it back exactly as
    // DocumentCommitCoordinator's ParkedTransactionGuard does around a real
    // recompute commit.
    ASSERT_TRUE(_document->parkTransactionForNestedCommit());
    _document->openTransaction("nested removal");
    _document->removeObject(objectName.c_str());
    // The nested transaction now holds a New record for `object` (removed
    // objects are tracked as status New; see Transaction::addObjectNew()):
    // mergeInto() has to reconcile it against the parent's Chn record rather
    // than just dropping the nested record, or the detached object leaks.
    _document->commitTransaction();
    _document->restoreParkedTransactionAfterNestedCommit();

    // The caller's own transaction is live again, carrying the merged
    // record; committing it is the caller's own responsibility, same as for
    // an ordinary edit.
    _document->commitTransaction();

    ASSERT_EQ(_document->getAvailableUndos(), 1);
    ASSERT_TRUE(_document->undo(booked));
    EXPECT_EQ(_document->getObject(objectName.c_str()), object);
    // Undoing the caller's step reverts everything it contained -- both the
    // label edit and the nested removal -- so the label returns to what it
    // was before the transaction opened, not to its mid-transaction value.
    EXPECT_STREQ(object->Label.getValue(), "NestedRemovalTarget");
}

TEST_F(RecomputeHandleTest, mergingANestedRemovalOfANewlyAddedObjectDestroysItWithoutLeaking)
{
    _document->setMaxUndoStackSize(20);
    _document->clearUndos();

    const int booked = _document->openTransaction("add then nested removal");
    ASSERT_GT(booked, 0);
    auto* object = _document->addObject<App::FeatureTest>("DelNewCancelTarget");
    ASSERT_NE(object, nullptr);
    const std::string objectName = object->getNameInDocument();
    // The caller's transaction now holds a Del record for `object` (Del
    // means the object was added during this transaction; undo would
    // remove it).

    ASSERT_TRUE(_document->parkTransactionForNestedCommit());
    _document->openTransaction("nested removal of the new object");
    _document->removeObject(objectName.c_str());
    // The nested transaction holds a New record for the same object
    // (removed during this transaction). Added-then-removed cancels out:
    // the merged step must do neither, and since nothing else owns the
    // now-detached object, mergeInto() has to destroy it right there or it
    // leaks. `object` is dangling from this point on.
    _document->commitTransaction();
    _document->restoreParkedTransactionAfterNestedCommit();
    _document->commitTransaction();

    EXPECT_EQ(_document->getObject(objectName.c_str()), nullptr);
    if (_document->getAvailableUndos() > 0) {
        EXPECT_TRUE(_document->undo(booked));
    }
    EXPECT_EQ(_document->getObject(objectName.c_str()), nullptr);
}


TEST_F(RecomputeHandleTest, nativeErrorSnapshotSurvivesNestedRecomputeAndReplay)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("NestedColumn");
    feature->Column.setValue("B");
    _document->recompute();
    const int before = feature->Value.getValue();
    auto* error = _document->addObject<App::FeatureTest>("ExistingError");
    error->ExceptionType.setValue(1);
    _document->recompute();
    error->purgeTouched();
    const std::string diagnostic = _document->getErrorDescription(error);
    const auto status = error->getStatus();
    _document->clearUndos();
    _document->openTransaction("nested recompute with existing error");
    feature->Column.setValue("E");
    ASSERT_EQ(_document->recompute({feature}), 1);
    const int after = feature->Value.getValue();
    ASSERT_NE(before, after);
    _document->commitTransaction();
    ASSERT_EQ(_document->getAvailableUndos(), 1);
    for (int cycle = 0; cycle < 2; ++cycle) {
        ASSERT_TRUE(_document->undo());
        EXPECT_EQ(feature->Value.getValue(), before);
        EXPECT_STREQ(_document->getErrorDescription(error), diagnostic.c_str());
        EXPECT_EQ(error->getStatus(), status);
        ASSERT_TRUE(_document->redo());
        EXPECT_EQ(feature->Value.getValue(), after);
        EXPECT_STREQ(_document->getErrorDescription(error), diagnostic.c_str());
        EXPECT_EQ(error->getStatus(), status);
    }
}

// Counts isAttachedToDocument() only when the source document's owner calls it.
// Traversal must not enter a foreign object, so a correct walk leaves this at zero.
class SourceLaneAttachmentProbe: public App::DocumentObject
{
public:
    explicit SourceLaneAttachmentProbe(const std::thread::id sourceLane)
        : _sourceLane(sourceLane)
    {}

    bool isAttachedToDocument() const override
    {
        if (std::this_thread::get_id() == _sourceLane) {
            _sourceLaneCalls.fetch_add(1, std::memory_order_relaxed);
        }
        return App::DocumentObject::isAttachedToDocument();
    }

    int sourceLaneCalls() const
    {
        return _sourceLaneCalls.load(std::memory_order_relaxed);
    }

private:
    std::thread::id _sourceLane;
    mutable std::atomic<int> _sourceLaneCalls {0};
};

class SyntheticForeignBacklinks
{
public:
    App::DocumentObject* source {nullptr};
    SourceLaneAttachmentProbe* probe {nullptr};
    App::DocumentObject* downstream {nullptr};
    App::Document* foreign {nullptr};
    std::string foreignName;
    const char* fromProp {"Probe"};
    const char* toProp {"Source"};

    ~SyntheticForeignBacklinks()
    {
        if (foreign && foreign->executionLane()) {
            try {
                foreign->executionLane()->dispatchToOwner([] {});
            }
            catch (...) {
            }
        }
        if (source && probe) {
            source->_removeBackLink(probe);
            source->_removeBackLinkProp(fromProp, probe, toProp);
        }
        if (probe && downstream) {
            probe->_removeBackLink(downstream);
        }
        if (foreign && App::GetApplication().getDocument(foreignName.c_str()) == foreign) {
            App::GetApplication().closeDocument(foreignName.c_str());
        }
    }
};

namespace {

struct BacklinkPause {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered {false};
    bool release {false};
    bool excluded {false};
    bool snapshotContainsWriter {false};
    bool mutateIfUnlocked {false};
    App::DocumentObject* writer {nullptr};
    App::DocumentObject* snapped {nullptr};
    std::vector<App::DocumentObject*> seen;
};

BacklinkPause* activeBacklinkPause = nullptr;
const App::DocumentObject* trappedGetDocumentObject = nullptr;
std::atomic<int>* trappedGetDocumentHits = nullptr;

struct ForeignPlanRemoval {
    App::Document* foreign {nullptr};
    std::string probeName;
    App::DocumentObject* probe {nullptr};
    std::atomic<int>* hits {nullptr};
    int hitsAfterRemoval {0};
    bool removed {false};
};

ForeignPlanRemoval* activeForeignPlanRemoval = nullptr;

struct PauseObservation {
    bool entered {false};
    bool excluded {false};
    bool snapshotContainsWriter {false};
    std::vector<App::DocumentObject*> seen;
};

void noteInListAdjacency(const App::DocumentObject& object)
{
    auto* state = activeBacklinkPause;
    if (!state) {
        return;
    }
    std::unique_lock lock(state->mutex);
    state->seen.push_back(const_cast<App::DocumentObject*>(&object));
    if (state->entered) {
        return;
    }
    state->entered = true;
    state->snapped = state->seen.back();
    state->cv.notify_all();
    // The writer signals on both the probe and its own timeout. A timed wait
    // returns while that thread is still storing `excluded`.
    state->cv.wait(lock, [&] { return state->release; });
    if (state->writer) {
        const auto& links = object.getInList();
        state->snapshotContainsWriter =
            std::ranges::find(links, state->writer) != links.end();
    }
}

void notePropAdjacency()
{
    auto* state = activeBacklinkPause;
    if (!state) {
        return;
    }
    std::unique_lock lock(state->mutex);
    if (state->entered) {
        return;
    }
    state->entered = true;
    state->cv.notify_all();
    // Same as noteInListAdjacency: stay paused until the writer signals.
    state->cv.wait(lock, [&] { return state->release; });
}

void probeBacklinkMutex(BacklinkPause& state)
{
    std::unique_lock lock(state.mutex);
    if (!state.cv.wait_for(lock, 3s, [&] { return state.entered; })) {
        state.release = true;
        state.cv.notify_all();
        return;
    }
    auto* snapped = state.snapped;
    auto* writer = state.writer;
    const bool mutate = state.mutateIfUnlocked;
    lock.unlock();

    bool excluded = true;
    if (App::Internal::recomputeBacklinkMutex().try_lock()) {
        App::Internal::recomputeBacklinkMutex().unlock();
        if (mutate && snapped && writer) {
            snapped->_addBackLink(writer);
        }
        excluded = false;
    }

    lock.lock();
    state.excluded = excluded;
    state.release = true;
    state.cv.notify_all();
}

template<typename Operation>
PauseObservation pauseDuringAdjacencyRead(Operation&& operation,
                                          const bool mutateIfUnlocked,
                                          App::DocumentObject* writer,
                                          const bool propertyReader)
{
    BacklinkPause state;
    state.mutateIfUnlocked = mutateIfUnlocked;
    state.writer = writer;
    activeBacklinkPause = &state;
    if (propertyReader) {
        App::Internal::inListExPropAdjacencyTestHook().store(&notePropAdjacency);
    }
    else {
        App::Internal::inListExAdjacencyTestHook().store(&noteInListAdjacency);
    }
    std::thread writerThread(probeBacklinkMutex, std::ref(state));
    struct Guard {
        std::thread& writerThread;
        bool propertyReader;
        bool joined {false};

        void joinWriter()
        {
            if (joined) {
                return;
            }
            if (writerThread.joinable()) {
                writerThread.join();
            }
            joined = true;
        }

        ~Guard()
        {
            if (propertyReader) {
                App::Internal::inListExPropAdjacencyTestHook().store(nullptr);
            }
            else {
                App::Internal::inListExAdjacencyTestHook().store(nullptr);
            }
            if (activeBacklinkPause) {
                std::lock_guard lock(activeBacklinkPause->mutex);
                activeBacklinkPause->release = true;
                activeBacklinkPause->cv.notify_all();
            }
            joinWriter();
            activeBacklinkPause = nullptr;
        }
    } guard {writerThread, propertyReader};

    std::forward<Operation>(operation)();
    // The writer's store of `excluded` happens-before this join. Copying the
    // observation first raced that store when the writer was still delayed.
    guard.joinWriter();
    PauseObservation observation;
    observation.entered = state.entered;
    observation.excluded = state.excluded;
    observation.snapshotContainsWriter = state.snapshotContainsWriter;
    observation.seen = state.seen;
    return observation;
}

void countTrappedGetDocument(const App::DocumentObject* object)
{
    if (trappedGetDocumentHits && object == trappedGetDocumentObject) {
        trappedGetDocumentHits->fetch_add(1, std::memory_order_relaxed);
    }
}

void removeForeignDependentAfterTraversal()
{
    auto* context = activeForeignPlanRemoval;
    if (!context || !context->foreign || !context->foreign->executionLane()) {
        return;
    }
    context->foreign->executionLane()->dispatchToOwner([context] {
        context->foreign->removeObject(context->probeName.c_str());
    });
    const auto& live = context->foreign->getObjects();
    context->removed = std::ranges::find(live, context->probe) == live.end();
    if (context->hits) {
        context->hitsAfterRemoval = context->hits->load(std::memory_order_relaxed);
    }
}

App::PropertyLink* addLink(App::DocumentObject* host, const char* name)
{
    return dynamic_cast<App::PropertyLink*>(host->addDynamicProperty("App::PropertyLink", name));
}

}  // namespace

TEST_F(RecomputeHandleTest, RootObjectsCountForeignBacklinksAndSerializeWriters)
{
    auto* target = _document->addObject<App::DocumentObject>("RootTarget");
    ASSERT_NE(target, nullptr);
    const auto foreignName = App::GetApplication().getUniqueDocumentName("rootForeign");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign");
    ASSERT_NE(foreign, nullptr);
    auto* foreignOwner = foreign->addObject<App::DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    target->_addBackLink(foreignOwner);
    std::vector<App::DocumentObject*> roots;
    const auto observation = pauseDuringAdjacencyRead(
        [&] { roots = _document->getRootObjects(); }, false, foreignOwner, false);
    EXPECT_TRUE(observation.entered);
    EXPECT_TRUE(observation.excluded);
    EXPECT_EQ(std::ranges::find(roots, target), roots.end());
    target->_removeBackLink(foreignOwner);
    roots = _document->getRootObjects();
    EXPECT_NE(std::ranges::find(roots, target), roots.end());
    App::GetApplication().closeDocument(foreignName.c_str());
}

TEST_F(RecomputeHandleTest, LocalBacklinkSnapshotExcludesForeignOwnersAndSerializesWriters)
{
    auto* target = _document->addObject<App::DocumentObject>("LocalSnapshotTarget");
    auto* local = _document->addObject<App::DocumentObject>("LocalSnapshotOwner");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(local, nullptr);
    const auto foreignName = App::GetApplication().getUniqueDocumentName("localSnapshotForeign");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign");
    ASSERT_NE(foreign, nullptr);
    auto* foreignOwner = foreign->addObject<App::DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    target->_addBackLink(local);
    target->_addBackLink(foreignOwner);
    std::vector<App::DocumentObject*> result;
    const auto observation = pauseDuringAdjacencyRead(
        [&] { result = target->getLocalInListSnapshot(); }, false, foreignOwner, false);
    EXPECT_TRUE(observation.entered);
    EXPECT_TRUE(observation.excluded);
    EXPECT_EQ(result, (std::vector<App::DocumentObject*> {local}));
    target->_removeBackLink(foreignOwner);
    target->_removeBackLink(local);
    App::GetApplication().closeDocument(foreignName.c_str());
}

TEST_F(RecomputeHandleTest, AsyncBacklinksDoNotCallForeignAttachment)
{
    ASSERT_NE(_document->executionLane(), nullptr);
    const auto sourceLane = _document->executionLane()->ownerThreadId();
    ASSERT_NE(sourceLane, std::this_thread::get_id());

    SyntheticForeignBacklinks links;
    links.foreignName = App::GetApplication().getUniqueDocumentName("asyncBacklinkForeign");
    links.foreign = App::GetApplication().newDocument(links.foreignName.c_str(), "Foreign");
    ASSERT_NE(links.foreign, nullptr);
    ASSERT_NE(links.foreign->executionLane(), nullptr);
    ASSERT_NE(links.foreign->executionLane()->ownerThreadId(), sourceLane);

    links.source = _document->addObject<App::FeatureTest>("BacklinkSource");
    links.downstream = _document->addObject<App::FeatureTest>("BacklinkDownstream");
    ASSERT_NE(links.source, nullptr);
    ASSERT_NE(links.downstream, nullptr);

    auto probeOwner = std::make_unique<SourceLaneAttachmentProbe>(sourceLane);
    links.probe = probeOwner.get();
    links.foreign->addObject(links.probe, "ForeignProbe");
    probeOwner.release();
    ASSERT_TRUE(links.probe->isAttachedToDocument());
    ASSERT_EQ(links.probe->getDocument(), links.foreign);
    ASSERT_EQ(links.probe->sourceLaneCalls(), 0);

    links.source->_addBackLink(links.probe);
    links.source->_addBackLinkProp(links.fromProp, links.probe, links.toProp);
    links.probe->_addBackLink(links.downstream);

    const App::DepEdge foreignEdge(links.probe, links.fromProp, links.source, links.toProp);
    std::unique_ptr<App::RecomputeHandle> handle;
    _document->executionLane()->dispatchToOwner([&] {
        const auto reached = links.source->getInListRecursive();
        EXPECT_NE(std::ranges::find(reached, links.probe), reached.end());
        EXPECT_NE(std::ranges::find(reached, links.downstream), reached.end());
        EXPECT_EQ(links.probe->sourceLaneCalls(), 0);

        const auto edges = links.source->getInListExProp(true);
        EXPECT_TRUE(edges.contains(foreignEdge));
        EXPECT_EQ(links.probe->sourceLaneCalls(), 0);

        links.source->touch();
        handle = _document->recomputeAsync({links.probe, links.source});
        EXPECT_NE(handle, nullptr);
        EXPECT_EQ(links.probe->sourceLaneCalls(), 0);
    });

    ASSERT_NE(handle, nullptr);
    ASSERT_TRUE(handle->cancel("foreign attachment probe"));
    const auto snapshot = handle->wait(30s);
    EXPECT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(links.probe->sourceLaneCalls(), 0);
}

TEST_F(RecomputeHandleTest, InListExReaderHoldsMutexAtFirstAdjacencyRead)
{
    auto* source = _document->addObject<App::DocumentObject>("InListSource");
    auto* dependent = _document->addObject<App::DocumentObject>("InListDependent");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dependent, nullptr);
    source->_addBackLink(dependent);
    EXPECT_TRUE(source->isInInList(dependent));
    EXPECT_FALSE(source->isInInList(nullptr));

    std::set<App::DocumentObject*> shallowSet;
    std::vector<App::DocumentObject*> shallowList;
    source->getInListEx(shallowSet, false, &shallowList);
    EXPECT_NE(std::ranges::find(shallowList, dependent), shallowList.end());
    const auto repeated = source->getInListEx(true);
    std::set<App::DocumentObject*> repeatedSet(repeated.begin(), repeated.end());
    source->getInListEx(repeatedSet, true, nullptr);
    EXPECT_EQ(repeatedSet.size(), repeated.size());

    const auto observation = pauseDuringAdjacencyRead(
        [&] {
            const auto reached = source->getInListRecursive();
            EXPECT_NE(std::ranges::find(reached, dependent), reached.end());
        },
        false,
        nullptr,
        false);
    EXPECT_TRUE(observation.entered);
    EXPECT_TRUE(observation.excluded);
    EXPECT_FALSE(observation.seen.empty());
    source->_removeBackLink(dependent);
}

TEST_F(RecomputeHandleTest, InListExPropReaderHoldsMutexAtFirstAdjacencyRead)
{
    auto* source = _document->addObject<App::DocumentObject>("PropSource");
    auto* dependent = _document->addObject<App::DocumentObject>("PropDependent");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dependent, nullptr);
    source->_addBackLinkProp("From", dependent, "To");
    const App::DepEdge edge(dependent, "From", source, "To");

    std::set<App::DepEdge> shallow;
    source->getInListExProp(shallow, false);
    EXPECT_TRUE(shallow.contains(edge));
    std::set<App::DepEdge> repeated {edge};
    source->getInListExProp(repeated, true);
    EXPECT_EQ(repeated.size(), 1U);

    const auto observation = pauseDuringAdjacencyRead(
        [&] {
            const auto edges = source->getInListExProp(true);
            EXPECT_TRUE(edges.contains(edge));
        },
        false,
        nullptr,
        true);
    EXPECT_TRUE(observation.entered);
    EXPECT_TRUE(observation.excluded);
    source->_removeBackLinkProp("From", dependent, "To");
}

TEST_F(RecomputeHandleTest, CyclicPlanSnapshotExcludesForeignBacklinkWriter)
{
    auto* first = _document->addObject<App::DocumentObject>("CycleFirst");
    auto* second = _document->addObject<App::DocumentObject>("CycleSecond");
    auto* sink = _document->addObject<App::DocumentObject>("CycleSink");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(sink, nullptr);
    auto* firstToSecond = addLink(first, "LinkSecond");
    auto* firstToSink = addLink(first, "LinkSink");
    auto* secondToFirst = addLink(second, "LinkFirst");
    ASSERT_NE(firstToSecond, nullptr);
    ASSERT_NE(firstToSink, nullptr);
    ASSERT_NE(secondToFirst, nullptr);
    firstToSecond->setValue(second);
    firstToSink->setValue(sink);
    secondToFirst->setValue(first);
    ASSERT_NE(std::ranges::find(first->getOutList(), second), first->getOutList().end());
    ASSERT_NE(std::ranges::find(first->getOutList(), sink), first->getOutList().end());
    ASSERT_TRUE(sink->getOutList().empty());
    ASSERT_NE(std::ranges::find(sink->getInList(), first), sink->getInList().end());

    const auto foreignName = App::GetApplication().getUniqueDocumentName("cycleWriter");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign");
    ASSERT_NE(foreign, nullptr);
    auto* writer = foreign->addObject<App::DocumentObject>("ForeignWriter");
    ASSERT_NE(writer, nullptr);
    struct ForeignGuard {
        std::string name;
        App::Document* document {nullptr};
        App::DocumentObject* host {nullptr};
        App::DocumentObject* writer {nullptr};
        ~ForeignGuard()
        {
            const bool linked = host && writer
                && std::ranges::find(host->getInList(), writer) != host->getInList().end();
            if (linked) {
                host->_removeBackLink(writer);
            }
            if (document && App::GetApplication().getDocument(name.c_str()) == document) {
                App::GetApplication().closeDocument(name.c_str());
            }
        }
    } foreignGuard {foreignName, foreign, first, writer};

    // A cycle makes getDependencyList fall through to partialTopologicalSort,
    // which copies every in-list and then copies the sink again while draining
    // output degree zero. topologicalSort is the same unlocked copy.
    const auto partial = pauseDuringAdjacencyRead(
        [&] {
            static_cast<void>(_document->getDependencyList(
                {first, second, sink}, App::Document::DepSort));
        },
        true,
        writer,
        false);
    EXPECT_TRUE(partial.entered);
    EXPECT_TRUE(partial.excluded);
    EXPECT_FALSE(partial.snapshotContainsWriter);
    EXPECT_GE(std::ranges::count(partial.seen, first), 1);
    EXPECT_GE(std::ranges::count(partial.seen, second), 1);
    EXPECT_GE(std::ranges::count(partial.seen, sink), 2);

    ASSERT_EQ(_document->getObjects().size(), 3U);
    const auto sorted = pauseDuringAdjacencyRead(
        [&] { static_cast<void>(_document->topologicalSort()); },
        true,
        writer,
        false);
    EXPECT_TRUE(sorted.entered);
    EXPECT_TRUE(sorted.excluded);
    EXPECT_FALSE(sorted.snapshotContainsWriter);
    EXPECT_GE(std::ranges::count(sorted.seen, first), 1);
    EXPECT_GE(std::ranges::count(sorted.seen, second), 1);
    EXPECT_GE(std::ranges::count(sorted.seen, sink), 1);
}

TEST_F(RecomputeHandleTest, RecursivePlanRejectsForeignDependentRemovedAfterTraversal)
{
    auto* feature = _document->addObject<App::FeatureTest>("RecursivePlanFeature");
    ASSERT_NE(feature, nullptr);
    const auto foreignName = App::GetApplication().getUniqueDocumentName("planForeign");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign");
    ASSERT_NE(foreign, nullptr);
    ASSERT_NE(foreign->executionLane(), nullptr);
    auto* probe = foreign->addObject<App::DocumentObject>("ForeignDependent");
    ASSERT_NE(probe, nullptr);
    feature->_addBackLink(probe);

    struct Guard {
        App::DocumentObject* feature {nullptr};
        App::DocumentObject* probe {nullptr};
        App::Document* foreign {nullptr};
        std::string name;
        ~Guard()
        {
            App::Internal::recursiveInListPlanTestHook().store(nullptr);
            App::Internal::documentObjectGetDocumentTestHook().store(nullptr);
            activeForeignPlanRemoval = nullptr;
            trappedGetDocumentObject = nullptr;
            trappedGetDocumentHits = nullptr;
            if (feature && probe) {
                feature->_removeBackLink(probe);
            }
            if (foreign && App::GetApplication().getDocument(name.c_str()) == foreign) {
                App::GetApplication().closeDocument(name.c_str());
            }
        }
    } guard {feature, probe, foreign, foreignName};

    const int transaction = foreign->executionLane()->dispatchToOwner([&] {
        return foreign->openTransaction("retain removed dependent");
    });
    ASSERT_GT(transaction, 0);

    std::atomic<int> hits {0};
    trappedGetDocumentObject = probe;
    trappedGetDocumentHits = &hits;
    ForeignPlanRemoval removal;
    removal.foreign = foreign;
    removal.probeName = probe->getNameInDocument();
    removal.probe = probe;
    removal.hits = &hits;
    activeForeignPlanRemoval = &removal;
    App::Internal::documentObjectGetDocumentTestHook().store(&countTrappedGetDocument);
    App::Internal::recursiveInListPlanTestHook().store(&removeForeignDependentAfterTraversal);

    bool rejected = false;
    try {
        static_cast<void>(App::Internal::makeGenericIsolatedRecomputeRequest(
            *_document, *feature, true));
    }
    catch (const std::invalid_argument& error) {
        const auto message = std::string(error.what());
        rejected = message.find("cross-document") != std::string::npos;
        EXPECT_NE(message.find("cross-document"), std::string::npos) << message;
    }
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(removal.removed);
    EXPECT_EQ(hits.load(), removal.hitsAfterRemoval);
    EXPECT_EQ(std::ranges::find(foreign->getObjects(), probe), foreign->getObjects().end());
}

TEST_F(RecomputeHandleTest, RecursiveTraversalSkipsDetachedAndExpiredBacklinks)
{
    auto* source = _document->addObject<App::DocumentObject>("DetachSource");
    auto* first = _document->addObject<App::DocumentObject>("DetachFirst");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(first, nullptr);
    const std::string firstName = first->getNameInDocument();
    source->_addBackLink(first);
    source->_addBackLinkProp("From", first, "To");
    const App::DepEdge firstEdge(first, "From", source, "To");

    // The transaction keeps the removed dependent alive but detached; the
    // traversal must read that state from the token, not call into the object.
    _document->openTransaction("retain a detached dependent");
    _document->removeObject(firstName.c_str());
    EXPECT_EQ(_document->getObject(firstName.c_str()), nullptr);
    const auto detached = source->getInListRecursive();
    EXPECT_EQ(std::ranges::find(detached, first), detached.end());
    EXPECT_FALSE(source->getInListExProp(true).contains(firstEdge));
    _document->abortTransaction();
    ASSERT_EQ(_document->getObject(firstName.c_str()), first);

    // A dependent destroyed outside a transaction expires its weak token. The
    // stale raw in-list entry must be skipped without dereferencing it.
    _document->removeObject(firstName.c_str());
    EXPECT_EQ(_document->getObject(firstName.c_str()), nullptr);
    const auto expired = source->getInListRecursive();
    EXPECT_EQ(std::ranges::find(expired, first), expired.end());
    EXPECT_FALSE(source->getInListExProp(true).contains(firstEdge));

    source->_removeBackLink(first);
    source->_removeBackLinkProp("From", first, "To");
}

TEST_F(RecomputeHandleTest, RootsIgnoreOnlyLinkParentsAcrossDocumentsAndUndo)
{
    auto* target = _document->addObject<App::FeatureTest>("RootTarget");
    ASSERT_NE(target, nullptr);
    const auto foreignName = App::GetApplication().getUniqueDocumentName("rootForeign");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str(), "Foreign");
    ASSERT_NE(foreign, nullptr);
    struct CloseForeign {
        std::string name;
        ~CloseForeign()
        {
            if (App::GetApplication().getDocument(name.c_str())) {
                App::GetApplication().closeDocument(name.c_str());
            }
        }
    } closeForeign {foreignName};

    _document->FileName.setValue(App::Application::getTempFileName("root-target.FCStd"));
    foreign->FileName.setValue(App::Application::getTempFileName("root-foreign.FCStd"));
    auto isRoot = [&] {
        const auto roots = _document->getRootObjectsIgnoreLinks();
        return std::ranges::find(roots, target) != roots.end();
    };
    auto isOrdinaryRoot = [&] {
        const auto roots = _document->getRootObjects();
        return std::ranges::find(roots, target) != roots.end();
    };
    EXPECT_TRUE(isRoot());
    EXPECT_TRUE(isOrdinaryRoot());

    auto* appLink = foreign->addObject<App::Link>("LinkParent");
    ASSERT_NE(appLink, nullptr);
    auto* firstLink = dynamic_cast<App::PropertyLinkGlobal*>(
        appLink->addDynamicProperty("App::PropertyLinkGlobal", "FirstReference"));
    ASSERT_NE(firstLink, nullptr);
    firstLink->setAllowExternal(true);
    firstLink->setValue(target);
    auto* secondLink = dynamic_cast<App::PropertyLinkGlobal*>(
        appLink->addDynamicProperty("App::PropertyLinkGlobal", "SecondReference"));
    ASSERT_NE(secondLink, nullptr);
    secondLink->setAllowExternal(true);
    secondLink->setValue(target);
    EXPECT_TRUE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot());
    firstLink->setValue(nullptr);
    EXPECT_TRUE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot()); // the second edge remains
    firstLink->setValue(target);

    const std::string appLinkName = appLink->getNameInDocument();
    foreign->openTransaction("remove linked parent");
    foreign->removeObject(appLinkName.c_str());
    EXPECT_EQ(foreign->getObject(appLinkName.c_str()), nullptr);
    EXPECT_TRUE(isRoot());
    EXPECT_TRUE(isOrdinaryRoot());
    foreign->abortTransaction();
    ASSERT_EQ(foreign->getObject(appLinkName.c_str()), appLink);
    EXPECT_TRUE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot());

    firstLink->setValue(nullptr);
    secondLink->setValue(nullptr);
    EXPECT_TRUE(isRoot());
    EXPECT_TRUE(isOrdinaryRoot());
    appLink->LinkedObject.setValue(target);
    EXPECT_TRUE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot());
    appLink->LinkedObject.setValue(nullptr);
    EXPECT_TRUE(isOrdinaryRoot());

    auto* parent = foreign->addObject<App::FeatureTest>("PlainParent");
    ASSERT_NE(parent, nullptr);
    auto* property = dynamic_cast<App::PropertyLinkGlobal*>(
        parent->addDynamicProperty("App::PropertyLinkGlobal", "ExternalReference"));
    ASSERT_NE(property, nullptr);
    property->setAllowExternal(true);
    property->setValue(target);
    EXPECT_FALSE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot());

    foreign->openTransaction("clear external reference");
    property->setValue(nullptr);
    EXPECT_TRUE(isRoot());
    foreign->abortTransaction();
    EXPECT_EQ(property->getValue(), target);
    EXPECT_FALSE(isRoot());
    property->setValue(nullptr);
    EXPECT_TRUE(isRoot());
    EXPECT_TRUE(isOrdinaryRoot());

    auto* localLink = _document->addObject<App::Link>("LocalLinkParent");
    ASSERT_NE(localLink, nullptr);
    localLink->LinkedObject.setValue(target);
    EXPECT_TRUE(isRoot());
    EXPECT_FALSE(isOrdinaryRoot());
    auto* localParent = _document->addObject<App::FeatureTest>("LocalPlainParent");
    ASSERT_NE(localParent, nullptr);
    auto* localReference = dynamic_cast<App::PropertyLink*>(
        localParent->addDynamicProperty("App::PropertyLink", "LocalReference"));
    ASSERT_NE(localReference, nullptr);
    localReference->setValue(target);
    EXPECT_FALSE(isRoot());
    localReference->setValue(nullptr);
    EXPECT_TRUE(isRoot());
    localLink->LinkedObject.setValue(nullptr);
    EXPECT_TRUE(isOrdinaryRoot());
}

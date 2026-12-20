// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include "App/Application.h"
#include "App/CollaborativeOperationRegistry.h"
#include "App/Document.h"
#include "App/DocumentCollaborationService.h"
#include "App/DocumentCommitCoordinator.h"
#include "App/DocumentExecutionLane.h"
#include "App/FeatureTest.h"
#include "App/MutationClassification.h"
#include "App/NativeRecomputeErrors.h"
#include "App/PropertyStandard.h"
#include "App/private/CollaborativeOperationRegistryInternal.h"
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

using namespace App;

namespace App
{
class DocumentObject;
}

static_assert(!std::is_default_constructible_v<DocumentCommitCoordinator>);
static_assert(!std::is_constructible_v<DocumentCommitCoordinator, Document&>);
static_assert(!std::is_copy_constructible_v<DocumentCommitCoordinator>);
static_assert(!std::is_copy_assignable_v<DocumentCommitCoordinator>);
static_assert(!std::is_constructible_v<DocumentCommitResult, Document*>);
static_assert(!std::is_constructible_v<DocumentCommitResult, DocumentObject*>);

using OpenTransactionByName = int (Document::*)(TransactionName, int);
using OpenTransactionByString = int (Document::*)(std::string, int);
using SetActiveTransaction = int (Document::*)(TransactionName, int);
using CommitTransaction = void (Document::*)();
using AbortTransaction = void (Document::*)() const;
using HistoryTransaction = bool (Document::*)(int);
using ClearTransactionHistory = void (Document::*)();

static_assert(std::is_same_v<
              decltype(static_cast<OpenTransactionByName>(&Document::openTransaction)),
              OpenTransactionByName>);
static_assert(std::is_same_v<
              decltype(static_cast<OpenTransactionByString>(&Document::openTransaction)),
              OpenTransactionByString>);
static_assert(std::is_same_v<decltype(&Document::commitTransaction), CommitTransaction>);
static_assert(std::is_same_v<decltype(&Document::abortTransaction), AbortTransaction>);
static_assert(std::is_same_v<decltype(&Document::setActiveTransaction), SetActiveTransaction>);
static_assert(std::is_same_v<decltype(&Document::undo), HistoryTransaction>);
static_assert(std::is_same_v<decltype(&Document::redo), HistoryTransaction>);
static_assert(std::is_same_v<decltype(&Document::clearUndos), ClearTransactionHistory>);

TEST(DocumentCommitResultTest, exposesStableStatusNames)
{
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::Committed), "Committed");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::StaleDocument), "StaleDocument");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::InvalidPreparedEdit),
                 "InvalidPreparedEdit");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::Conflict), "Conflict");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::Cancelled), "Cancelled");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::Unsupported), "Unsupported");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::Busy), "Busy");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::ApplyFailed), "ApplyFailed");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::RecomputeFailed),
                 "RecomputeFailed");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::PostconditionFailed),
                 "PostconditionFailed");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::PublicationFailed),
                 "PublicationFailed");
    EXPECT_STREQ(documentCommitStatusName(DocumentCommitStatus::RollbackFailed),
                 "RollbackFailed");
}

TEST(DocumentCommitResultTest, committedPredicateReflectsOnlyCommittedStatus)
{
    DocumentCommitResult committed;
    committed.status = DocumentCommitStatus::Committed;
    DocumentCommitResult conflict;
    conflict.status = DocumentCommitStatus::Conflict;

    EXPECT_TRUE(committed.committed());
    EXPECT_FALSE(conflict.committed());
}

TEST(DocumentCommitCoordinatorContractTest, constructionIsRestrictedToCollaborationService)
{
    EXPECT_FALSE((std::is_constructible_v<DocumentCommitCoordinator, Document&>));
    EXPECT_FALSE(std::is_copy_constructible_v<DocumentCommitCoordinator>);
}

class NativeRecomputeRequestCaptureTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        auto& application = GetApplication();
        documentName = application.getUniqueDocumentName("RecomputeCapture");
        document = application.newDocument(documentName.c_str());
    }

    void TearDown() override
    {
        if (!foreignDocumentName.empty()) {
            GetApplication().closeDocument(foreignDocumentName.c_str());
        }
        GetApplication().closeDocument(documentName.c_str());
    }

    std::string documentName;
    std::string foreignDocumentName;
    Document* document {};
};

TEST_F(NativeRecomputeRequestCaptureTest, recordsRepeatedTouchesOfAlreadyDirtyObjects)
{
    auto* object = document->addObject("App::DocumentObject", "Target");
    object->touch();
    Internal::NativeRecomputeRequests requests;
    Internal::NativeRecomputeRequestCapture capture(*document, requests);

    object->touch();
    EXPECT_EQ(requests, (Internal::NativeRecomputeRequests {object}));
    requests.clear();
    object->touch();
    EXPECT_EQ(requests, (Internal::NativeRecomputeRequests {object}));
}

TEST_F(NativeRecomputeRequestCaptureTest, nestedCapturesRestoreThePreviousScope)
{
    auto* first = document->addObject("App::DocumentObject", "First");
    auto* second = document->addObject("App::DocumentObject", "Second");
    auto* third = document->addObject("App::DocumentObject", "Third");
    auto* outside = document->addObject("App::DocumentObject", "Outside");
    Internal::NativeRecomputeRequests outerRequests;
    Internal::NativeRecomputeRequests innerRequests;
    {
        Internal::NativeRecomputeRequestCapture outer(*document, outerRequests);
        first->touch();
        {
            Internal::NativeRecomputeRequestCapture inner(*document, innerRequests);
            second->touch();
        }
        third->touch();
    }
    outside->touch();

    EXPECT_EQ(outerRequests, (Internal::NativeRecomputeRequests {first, second, third}));
    EXPECT_EQ(innerRequests, (Internal::NativeRecomputeRequests {second}));
}

TEST_F(NativeRecomputeRequestCaptureTest, ignoresObjectsFromOtherDocuments)
{
    auto* object = document->addObject("App::DocumentObject", "Target");
    foreignDocumentName = GetApplication().getUniqueDocumentName("ForeignRecomputeCapture");
    auto* foreignDocument = GetApplication().newDocument(foreignDocumentName.c_str());
    auto* foreignObject = foreignDocument->addObject("App::DocumentObject", "Foreign");
    DocumentObject detached;
    Internal::NativeRecomputeRequests requests;
    Internal::NativeRecomputeRequestCapture capture(*document, requests);

    Internal::NativeRecomputeRequestCapture::record(detached);
    Internal::NativeRecomputeRequestCapture::record(*foreignObject);
    Internal::NativeRecomputeRequestCapture::record(*object);

    EXPECT_EQ(requests, (Internal::NativeRecomputeRequests {object}));
}

TEST_F(NativeRecomputeRequestCaptureTest, isolatesCapturesBetweenThreads)
{
    auto* first = document->addObject("App::DocumentObject", "OwnerThread");
    auto* second = document->addObject("App::DocumentObject", "WorkerThread");
    Internal::NativeRecomputeRequests ownerRequests;
    Internal::NativeRecomputeRequests workerRequests;
    Internal::NativeRecomputeRequestCapture ownerCapture(*document, ownerRequests);

    std::thread worker([&] {
        Internal::NativeRecomputeRequestCapture::record(*first);
        Internal::NativeRecomputeRequestCapture workerCapture(*document, workerRequests);
        Internal::NativeRecomputeRequestCapture::record(*second);
    });
    worker.join();

    EXPECT_TRUE(ownerRequests.empty());
    EXPECT_EQ(workerRequests, (Internal::NativeRecomputeRequests {second}));
    Internal::NativeRecomputeRequestCapture::record(*first);
    EXPECT_EQ(ownerRequests, (Internal::NativeRecomputeRequests {first}));
}

namespace
{

constexpr std::string_view PostAdmissionProbeOperationType =
    "App.Test.PostAdmissionRevisionProbe";

std::mutex postAdmissionWaitMutex;
std::condition_variable postAdmissionWaitCv;
std::atomic<std::thread::id> postAdmissionExpectedThread {};
std::atomic<bool> postAdmissionWaitObserved {false};

void recordPostAdmissionWait()
{
    if (std::this_thread::get_id()
        != postAdmissionExpectedThread.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(postAdmissionWaitMutex);
        postAdmissionWaitObserved.store(true, std::memory_order_release);
    }
    postAdmissionWaitCv.notify_all();
}

class PostAdmissionWaitProbe final
{
public:
    explicit PostAdmissionWaitProbe(std::thread::id expectedThread)
    {
        postAdmissionWaitObserved.store(false, std::memory_order_release);
        postAdmissionExpectedThread.store(expectedThread, std::memory_order_release);
        Internal::setAdmissionBlockedHookForTesting(&recordPostAdmissionWait);
    }

    ~PostAdmissionWaitProbe()
    {
        Internal::setAdmissionBlockedHookForTesting(nullptr);
        postAdmissionExpectedThread.store(std::thread::id {}, std::memory_order_release);
    }

    PostAdmissionWaitProbe(const PostAdmissionWaitProbe&) = delete;
    PostAdmissionWaitProbe& operator=(const PostAdmissionWaitProbe&) = delete;

    [[nodiscard]] bool wait() const
    {
        std::unique_lock lock(postAdmissionWaitMutex);
        return postAdmissionWaitCv.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(5)),
            [] { return postAdmissionWaitObserved.load(std::memory_order_acquire); });
    }
};

struct PostAdmissionApplyCounter
{
    std::atomic<int> calls {0};
};

std::mutex postAdmissionCounterMutex;
std::unordered_map<std::string, std::shared_ptr<PostAdmissionApplyCounter>> postAdmissionCounters;

class PostAdmissionProbeOperation final: public CollaborativeOperation
{
public:
    PostAdmissionProbeOperation(std::string targetName,
                                std::string targetIdentity,
                                std::string propertyName,
                                long newValue,
                                std::string token)
        : _targetName(std::move(targetName))
        , _targetIdentity(std::move(targetIdentity))
        , _propertyName(std::move(propertyName))
        , _newValue(newValue)
        , _token(std::move(token))
    {}

    [[nodiscard]] std::string_view typeId() const noexcept override
    {
        return PostAdmissionProbeOperationType;
    }

    void apply(Document& document) const override
    {
        std::shared_ptr<PostAdmissionApplyCounter> counter;
        {
            std::lock_guard lock(postAdmissionCounterMutex);
            const auto found = postAdmissionCounters.find(_token);
            if (found != postAdmissionCounters.end()) {
                counter = found->second;
            }
        }
        if (counter) {
            counter->calls.fetch_add(1, std::memory_order_acq_rel);
        }
        auto* target = document.getObject(_targetName.c_str());
        if (!target || document.collaborationObjectIdentity(*target) != _targetIdentity) {
            throw std::runtime_error("post-admission target became stale");
        }
        auto* property = dynamic_cast<PropertyInteger*>(
            target->getPropertyByName(_propertyName.c_str()));
        if (!property) {
            throw std::runtime_error("post-admission target integer property missing");
        }
        property->setValue(_newValue);
    }

    [[nodiscard]] CollaborativePostconditionResult
    checkPostcondition(const Document& document) const override
    {
        const auto* target = document.getObject(_targetName.c_str());
        const auto* property = target
            ? dynamic_cast<const PropertyInteger*>(
                  target->getPropertyByName(_propertyName.c_str()))
            : nullptr;
        return {target && property
                    && document.collaborationObjectIdentity(*target) == _targetIdentity
                    && property->getValue() == _newValue,
                "post-admission probe property must equal the prepared integer value"};
    }

private:
    std::string _targetName;
    std::string _targetIdentity;
    std::string _propertyName;
    long _newValue;
    std::string _token;
};

void ensurePostAdmissionProbeRegistered()
{
    static std::once_flag once;
    std::call_once(once, [] {
        static_cast<void>(Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(PostAdmissionProbeOperationType),
            [](const Document& document, const CollaborativeOperationIntent& intent) {
                const auto& targetName = intent.arguments.at("target");
                const auto& propertyName = intent.arguments.at("property");
                const long value = std::stol(intent.arguments.at("value"));
                const auto& token = intent.arguments.at("token");
                const auto* target = document.getObject(targetName.c_str());
                if (!target) {
                    throw std::invalid_argument("post-admission probe target missing");
                }
                const std::string identity = document.collaborationObjectIdentity(*target);
                const auto propKey = DocumentRevisionKey::objectProperty(targetName, propertyName);
                const auto modelKey = DocumentRevisionKey::objectModel(targetName);
                return CollaborativeOperationPreparation {
                    {DocumentRevisionKey::objectExistence(targetName),
                     modelKey,
                     propKey,
                     DocumentRevisionKey::objectStructure(targetName),
                     DocumentRevisionKey::unknownModelMutation()},
                    {modelKey, propKey},
                    {{modelKey, identity}, {propKey, identity}},
                    std::make_unique<const PostAdmissionProbeOperation>(
                        targetName, identity, propertyName, value, token)};
            }));
    });
}

class DocumentCommitCoordinatorPostAdmissionTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        ensurePostAdmissionProbeRegistered();
    }

    void SetUp() override
    {
        _docName = GetApplication().getUniqueDocumentName("PostAdmissionRevision");
        _document = GetApplication().newDocument(_docName.c_str(), "PostAdmissionRevision");
        ASSERT_NE(_document, nullptr);
        _target = _document->addObject<FeatureTest>("Target");
        ASSERT_NE(_target, nullptr);
        _noRecomputeCounter = dynamic_cast<PropertyInteger*>(_target->addDynamicProperty(
            "App::PropertyInteger",
            "NoRecomputeCounter",
            "Test",
            "No-recompute test counter",
            Prop_NoRecompute));
        ASSERT_NE(_noRecomputeCounter, nullptr);
        _noRecomputeCounter->setValue(10);
        _target->Integer.setValue(10);
        _document->recompute();
        ASSERT_FALSE(_document->mustExecute());
        _session = _document->collaborationService().beginEditSession("post-admission-test");
        _counter = std::make_shared<PostAdmissionApplyCounter>();
        _token = _docName + "-probe";
        std::lock_guard lock(postAdmissionCounterMutex);
        postAdmissionCounters[_token] = _counter;
    }

    void TearDown() override
    {
        {
            std::lock_guard lock(postAdmissionCounterMutex);
            postAdmissionCounters.erase(_token);
        }
        if (_document && GetApplication().getDocument(_docName.c_str()) == _document) {
            GetApplication().closeDocument(_docName.c_str());
        }
        _document = nullptr;
    }

    PreparedEdit prepareSet(const std::string& operationId,
                            const std::string& propertyName,
                            const long value)
    {
        CollaborativeOperationIntent intent;
        intent.operationType = std::string(PostAdmissionProbeOperationType);
        intent.arguments = {{"target", "Target"},
                            {"property", propertyName},
                            {"value", std::to_string(value)},
                            {"token", _token}};
        return _document->collaborationService().prepareEdit(
            _session.sessionId(), operationId, intent, "post-admission-test");
    }

    std::string _docName;
    Document* _document {nullptr};
    FeatureTest* _target {nullptr};
    PropertyInteger* _noRecomputeCounter {nullptr};
    EditSession _session {"placeholder", "placeholder", 1};
    std::shared_ptr<PostAdmissionApplyCounter> _counter;
    std::string _token;
};

TEST_F(DocumentCommitCoordinatorPostAdmissionTest,
       postAdmissionValidationRejectsStaleRevisionBeforeApplyEffects)
{
    const auto propKey = DocumentRevisionKey::objectProperty("Target", "NoRecomputeCounter");
    const auto revBefore = _document->collaborationRevisions().current(propKey);
    auto prepared = prepareSet("stale-during-wait", "NoRecomputeCounter", 50);

    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    PostAdmissionWaitProbe blocked(lane->ownerThreadId());

    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());

    DocumentCommitResult result;
    std::thread committer([&] {
        result = _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    struct JoinGuard
    {
        std::thread& thread;
        std::unique_ptr<CollaborationExternalTouchLease>& lease;
        ~JoinGuard()
        {
            lease.reset();
            if (thread.joinable()) {
                thread.join();
            }
        }
    } guard {committer, lease};

    ASSERT_TRUE(blocked.wait());
    EXPECT_EQ(_counter->calls.load(std::memory_order_acquire), 0);

    _noRecomputeCounter->setValue(99);
    _target->purgeTouched();
    ASSERT_FALSE(_document->mustExecute());
    const auto revAfter = _document->collaborationRevisions().current(propKey);
    ASSERT_GT(revAfter, revBefore);

    lease.reset();
    committer.join();

    EXPECT_EQ(result.status, DocumentCommitStatus::Conflict) << result.message;
    EXPECT_EQ(_counter->calls.load(std::memory_order_acquire), 0)
        << "stale prepared edit ran apply() before post-admission revision validation";
    EXPECT_EQ(_noRecomputeCounter->getValue(), 99);
    const auto propConflict = std::find_if(
        result.conflicts.begin(),
        result.conflicts.end(),
        [&](const DocumentRevisionConflict& conflict) { return conflict.key == propKey; });
    ASSERT_NE(propConflict, result.conflicts.end());
    EXPECT_EQ(propConflict->expected, revBefore);
    EXPECT_EQ(propConflict->current, revAfter);
}

TEST_F(DocumentCommitCoordinatorPostAdmissionTest,
       postAdmissionValidationPrefersConflictOverPendingRecompute)
{
    const auto propKey = DocumentRevisionKey::objectProperty("Target", "Integer");
    const auto revBefore = _document->collaborationRevisions().current(propKey);
    auto prepared = prepareSet("dirty-during-wait", "Integer", 50);

    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    PostAdmissionWaitProbe blocked(lane->ownerThreadId());

    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());

    DocumentCommitResult result;
    std::thread committer([&] {
        result = _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    struct JoinGuard
    {
        std::thread& thread;
        std::unique_ptr<CollaborationExternalTouchLease>& lease;
        ~JoinGuard()
        {
            lease.reset();
            if (thread.joinable()) {
                thread.join();
            }
        }
    } guard {committer, lease};

    ASSERT_TRUE(blocked.wait());
    EXPECT_EQ(_counter->calls.load(std::memory_order_acquire), 0);

    _target->Integer.setValue(99);
    ASSERT_TRUE(_document->mustExecute());
    const auto revAfter = _document->collaborationRevisions().current(propKey);
    ASSERT_GT(revAfter, revBefore);

    lease.reset();
    committer.join();

    EXPECT_EQ(result.status, DocumentCommitStatus::Conflict) << result.message;
    EXPECT_EQ(_counter->calls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(_target->Integer.getValue(), 99);
}

TEST_F(DocumentCommitCoordinatorPostAdmissionTest,
       postAdmissionValidationCommitsWhenRevisionsRemainFreshAfterWait)
{
    auto prepared = prepareSet("fresh-after-wait", "NoRecomputeCounter", 50);

    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    PostAdmissionWaitProbe blocked(lane->ownerThreadId());

    auto lease = std::make_unique<CollaborationExternalTouchLease>();
    ASSERT_TRUE(lease->acquired());

    DocumentCommitResult result;
    std::thread committer([&] {
        result = _document->collaborationService().commitEdit(_session.sessionId(), prepared);
    });
    struct JoinGuard
    {
        std::thread& thread;
        std::unique_ptr<CollaborationExternalTouchLease>& lease;
        ~JoinGuard()
        {
            lease.reset();
            if (thread.joinable()) {
                thread.join();
            }
        }
    } guard {committer, lease};

    ASSERT_TRUE(blocked.wait());
    lease.reset();
    committer.join();

    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(_counter->calls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(_noRecomputeCounter->getValue(), 50);
}

}  // namespace

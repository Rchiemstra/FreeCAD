// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectGroup.h>
#include <App/FeatureTest.h>
#include <App/MutationClassification.h>
#include <App/PropertyLinks.h>
#include <App/RecoveryAdmission.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Exception.h>
#include <Base/Tools.h>
#include <src/App/InitApplication.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <optional>
#include <thread>

namespace App
{
namespace
{

class CollaborationAuthorityRemovalTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        static unsigned int sequence = 0;
        _name = "CollaborationAuthorityRemoval" + std::to_string(++sequence);
        _document = GetApplication().newDocument(_name.c_str());
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        if (GetApplication().getDocument(_name.c_str())) {
            GetApplication().closeDocument(_name.c_str());
        }
    }

    Document& document() const
    {
        return *_document;
    }

private:
    std::string _name;
    Document* _document {nullptr};
};

TEST_F(CollaborationAuthorityRemovalTest, ordinaryDocumentOperationsNeedNoExternalCapability)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);

    EXPECT_NO_THROW(object->Label.setValue("Changed without an external capability"));
    EXPECT_NO_THROW(document().openTransaction("ordinary edit"));
    EXPECT_NO_THROW(object->Label.setValue("Transactional edit"));
    EXPECT_NO_THROW(document().commitTransaction());
    EXPECT_NO_THROW(document().recompute());
    EXPECT_NO_THROW(document().removeObject(object->getNameInDocument()));
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationStillRejectsCrossDocumentMutation)
{
    const std::string otherName = "CollaborationAuthorityRemovalOther";
    if (GetApplication().getDocument(otherName.c_str())) {
        GetApplication().closeDocument(otherName.c_str());
    }
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(enforceAtomicPresentationMutationTarget(document()));
    try {
        enforceAtomicPresentationMutationTarget(*other);
        FAIL() << "cross-document mutation unexpectedly admitted";
    }
    catch (const Base::RuntimeError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find(document().getName()), std::string::npos);
        EXPECT_NE(message.find(other->getName()), std::string::npos);
    }
    endAtomicPresentationMutationTarget(document());

    EXPECT_NO_THROW(other->addObject("App::FeatureTest", "AfterAudit"));
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, preparedLifecycleErrorNamesTargetAndRecoveryTool)
{
    beginAtomicPresentationMutationTarget(document());
    try {
        enforceCollaborationLifecycleMutationAllowed();
        FAIL() << "document lifecycle mutation unexpectedly admitted";
    }
    catch (const Base::RuntimeError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find(document().getName()), std::string::npos);
        EXPECT_NE(message.find("create_document"), std::string::npos);
    }
    endAtomicPresentationMutationTarget(document());
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationGuardAcceptsNullMutationFunnels)
{
    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(enforceAtomicPresentationMutationTarget(nullptr));
    endAtomicPresentationMutationTarget(document());
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationAdmissionActiveTracksAnyTarget)
{
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());

    beginAtomicPresentationMutationTarget(document());
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
    // Admission is process-scoped: other threads must see it as well.
    bool activeOnWorker = false;
    std::thread worker([&] { activeOnWorker = atomicPresentationMutationAdmissionActive(); });
    worker.join();
    EXPECT_TRUE(activeOnWorker);

    beginAtomicPresentationMutationTarget(document());
    endAtomicPresentationMutationTarget(document());
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive()) << "nested end released admission";

    endAtomicPresentationMutationTarget(document());
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshKeepsAdmissionOutUntilOuterScopeEnds)
{
    const auto tryAdmission = [&] {
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    };

    {
        LivePresentationRefreshScope outer;
        ASSERT_TRUE(outer.acquired());
        EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
        // Admission on the refresh thread must also refuse: a provider may
        // re-enter from its callback before the outer refresh has returned.
        EXPECT_THROW(tryAdmission(), Base::RuntimeError);
        {
            LivePresentationRefreshScope inner;
            ASSERT_TRUE(inner.acquired());
            EXPECT_THROW(tryAdmission(), Base::RuntimeError);
        }
        EXPECT_THROW(tryAdmission(), Base::RuntimeError)
            << "nested refresh teardown released the outer reservation";
    }
    EXPECT_NO_THROW(tryAdmission());
}

TEST_F(CollaborationAuthorityRemovalTest,
       livePresentationRefreshExceptionUnwindReleasesNestedReservations)
{
    bool outerAcquired = false;
    bool innerAcquired = false;
    EXPECT_THROW(
        [&] {
            LivePresentationRefreshScope outer;
            outerAcquired = outer.acquired();
            LivePresentationRefreshScope inner;
            innerAcquired = inner.acquired();
            throw Base::RuntimeError("presentation callback failed");
        }(),
        Base::RuntimeError);
    EXPECT_TRUE(outerAcquired);
    EXPECT_TRUE(innerAcquired);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
    LivePresentationRefreshScope afterUnwind;
    EXPECT_TRUE(afterUnwind.acquired());
}

struct AdmissionContender
{
    explicit AdmissionContender(Document& document)
        : _thread([this, &document] {
            while (!_stop.load(std::memory_order_relaxed)) {
                try {
                    beginAtomicPresentationMutationTarget(document);
                    endAtomicPresentationMutationTarget(document);
                    _admitted.fetch_add(1, std::memory_order_relaxed);
                }
                catch (const LivePresentationRefreshInProgress&) {
                    _attempts.fetch_add(1, std::memory_order_relaxed);
                }
            }
        })
    {}

    ~AdmissionContender()
    {
        _stop.store(true, std::memory_order_relaxed);
        _thread.join();
    }

    void waitForContention() const
    {
        while (_attempts.load(std::memory_order_relaxed) < 10) {
            std::this_thread::yield();
        }
    }

    int admitted() const
    {
        return _admitted.load(std::memory_order_relaxed);
    }

    std::atomic<bool> _stop {false};
    std::atomic<int> _attempts {0};
    std::atomic<int> _admitted {0};
    std::thread _thread;
};

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshSucceedsUnderAdmissionMutexContention)
{
    {
        LivePresentationRefreshScope outer;
        ASSERT_TRUE(outer.acquired());
        AdmissionContender contender(document());
        contender.waitForContention();

        int nestedFailures = 0;
        for (int i = 0; i < 5000; ++i) {
            LivePresentationRefreshScope inner;
            if (!inner.acquired()) {
                ++nestedFailures;
            }
            else {
                LivePresentationRefreshScope deep;
                if (!deep.acquired()) {
                    ++nestedFailures;
                }
            }
        }
        EXPECT_EQ(nestedFailures, 0);
        EXPECT_EQ(contender.admitted(), 0);
    }

    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshInsideRecoveryAdmissionUnderContention)
{
    const auto verifyNestedScopes = [&] {
        AdmissionContender contender(document());
        contender.waitForContention();
        int nestedFailures = 0;
        for (int i = 0; i < 5000; ++i) {
            LivePresentationRefreshScope inner;
            if (!inner.acquired()) {
                ++nestedFailures;
            }
        }
        EXPECT_EQ(nestedFailures, 0);
        EXPECT_EQ(contender.admitted(), 0);
    };

    {
        RecoveryAdmission recovery;
        ASSERT_TRUE(recovery.tryAcquire());
        verifyNestedScopes();
    }

    std::atomic<bool> workerDone {false};
    std::thread worker([&] {
        RecoveryAdmission recovery;
        recovery.acquire();
        verifyNestedScopes();
        workerDone.store(true, std::memory_order_release);
    });
    worker.join();
    EXPECT_TRUE(workerDone.load(std::memory_order_acquire));

    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       livePresentationRefreshCannotBypassReadOnlyMutationTarget)
{
    auto* object = document().addObject("App::FeatureTest", "RefreshReadOnlyTarget");
    ASSERT_NE(object, nullptr);
    const auto labelBefore = object->Label.getStrValue();

    beginCollaborationReadOnlyMutationTarget(document());
    {
        LivePresentationRefreshScope refresh;
        EXPECT_FALSE(refresh.acquired());
        EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
        EXPECT_THROW(object->Label.setValue("Forbidden refresh write"), Base::RuntimeError);
        EXPECT_EQ(object->Label.getStrValue(), labelBefore);
    }
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
    endCollaborationReadOnlyMutationTarget(document());

    EXPECT_NO_THROW(object->Label.setValue("Ordinary write after validation"));
    LivePresentationRefreshScope refresh;
    EXPECT_TRUE(refresh.acquired());
    EXPECT_NO_THROW(object->Label.setValue("Ordinary refresh write"));
    EXPECT_EQ(object->Label.getStrValue(), "Ordinary refresh write");
}

// Regression: closing a document on its lane thread marks every object Destroy
// in ~Document(); while another document held atomic presentation admission the
// guard threw from that destructor and std::terminate aborted TestArchGui.
TEST_F(CollaborationAuthorityRemovalTest, destroyStatusIgnoresForeignAtomicPresentation)
{
    const auto otherName = GetApplication().getUniqueDocumentName("DestroyStatusOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "Doomed");
    ASSERT_NE(object, nullptr);

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(object->setStatus(ObjectStatus::Destroy, true));
    // Other status changes on the foreign document stay guarded.
    EXPECT_THROW(object->setStatus(ObjectStatus::Error, true), Base::RuntimeError);
    endAtomicPresentationMutationTarget(document());

    object->setStatus(ObjectStatus::Destroy, false);
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, runtimeLockerStatusBitsIgnoreForeignAtomicPresentation)
{
    auto* object = document().addObject("App::FeatureTest", "LockerTarget");
    ASSERT_NE(object, nullptr);
    const auto otherName = GetApplication().getUniqueDocumentName("RuntimeLockerOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    using PropertyStatusLocker = Base::ObjectStatusLocker<Property::Status, Property>;
    beginAtomicPresentationMutationTarget(*other);
    // An ObjectStatusLocker destructor that throws terminates the process.
    EXPECT_NO_THROW({
        PropertyStatusLocker locker(Property::User1, &object->Label);
        EXPECT_TRUE(object->Label.testStatus(Property::User1));
    });
    EXPECT_FALSE(object->Label.testStatus(Property::User1));
    // Persisted status bits stay guarded.
    EXPECT_THROW(object->Label.setStatus(Property::ReadOnly, true), Base::RuntimeError);
    EXPECT_FALSE(object->Label.testStatus(Property::ReadOnly));
    endAtomicPresentationMutationTarget(*other);

    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       concurrentSecondDocumentCannotAcquirePreparedMutationAdmission)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("ConcurrentAdmissionOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    bool rejected = false;
    beginAtomicPresentationMutationTarget(document());
    std::thread worker([&] {
        try {
            beginAtomicPresentationMutationTarget(*other);
            endAtomicPresentationMutationTarget(*other);
        }
        catch (const Base::Exception&) {
            rejected = true;
        }
    });
    worker.join();
    endAtomicPresentationMutationTarget(document());

    EXPECT_TRUE(rejected);
    EXPECT_NO_THROW(beginAtomicPresentationMutationTarget(*other));
    endAtomicPresentationMutationTarget(*other);
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       deniedRevisionReservationCommitAndCancelReleaseForeignIndexImmediately)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("RevisionReservationOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const auto key = DocumentRevisionKey::unknownModelMutation();
    const auto revisionBefore = other->collaborationRevisions().current(key);

    auto deniedCommit = other->collaborationRevisions().reservePublication(
        {}, {{key, std::nullopt}});
    ASSERT_TRUE(deniedCommit.ready());
    beginAtomicPresentationMutationTarget(document());
    const auto observations = deniedCommit.commit();
    EXPECT_TRUE(observations.empty());
    EXPECT_FALSE(deniedCommit.ready());
    EXPECT_EQ(other->collaborationRevisions().current(key), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    auto deniedCancel = other->collaborationRevisions().reservePublication(
        {}, {{key, std::nullopt}});
    ASSERT_TRUE(deniedCancel.ready());
    beginAtomicPresentationMutationTarget(document());
    deniedCancel.cancel();
    EXPECT_FALSE(deniedCancel.ready());
    EXPECT_EQ(other->collaborationRevisions().current(key), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       revisionAdmissionIsAtomicWithTheIndexedMutation)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("AtomicRevisionAdmissionOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto& index = other->collaborationRevisions();
    const auto revisionBefore =
        index.current(DocumentRevisionKey::unknownModelMutation());
    const auto identityBefore = index.documentIdentity();
    ASSERT_TRUE(identityBefore.has_value());

    auto bindBlocker = index.reservePublication({}, {});
    ASSERT_TRUE(bindBlocker.ready());
    std::atomic_bool bindStarted {false};
    std::atomic_bool bindRejected {false};
    std::thread bindWorker([&] {
        bindStarted.store(true, std::memory_order_release);
        try {
            index.bindDocumentIdentity(identityBefore->documentInstanceId,
                                       identityBefore->lifecycleEpoch + 1);
        }
        catch (const Base::Exception&) {
            bindRejected.store(true, std::memory_order_release);
        }
    });
    while (!bindStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    beginAtomicPresentationMutationTarget(document());
    bindBlocker.cancel();
    bindWorker.join();
    EXPECT_TRUE(bindRejected.load(std::memory_order_acquire));
    const auto identityAfterDeniedBind = index.documentIdentity();
    ASSERT_TRUE(identityAfterDeniedBind.has_value());
    EXPECT_EQ(identityAfterDeniedBind->lifecycleEpoch,
              identityBefore->lifecycleEpoch);
    endAtomicPresentationMutationTarget(document());

    auto reserveBlocker = index.reservePublication({}, {});
    ASSERT_TRUE(reserveBlocker.ready());
    std::atomic_bool reserveStarted {false};
    std::atomic_bool reserveRejected {false};
    std::thread reserveWorker([&] {
        reserveStarted.store(true, std::memory_order_release);
        try {
            auto denied = index.reservePublication(
                {}, {{DocumentRevisionKey::unknownModelMutation(), std::nullopt}});
            denied.cancel();
        }
        catch (const Base::Exception&) {
            reserveRejected.store(true, std::memory_order_release);
        }
    });
    while (!reserveStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    beginAtomicPresentationMutationTarget(document());
    reserveBlocker.cancel();
    reserveWorker.join();
    EXPECT_TRUE(reserveRejected.load(std::memory_order_acquire));
    EXPECT_EQ(index.current(DocumentRevisionKey::unknownModelMutation()), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    auto afterBoundary = index.reservePublication({}, {});
    EXPECT_TRUE(afterBoundary.ready());
    afterBoundary.cancel();
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, recomputeBecomesStableAfterPendingRemoval)
{
    auto* object = document().addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    document().removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int stableCalls = 0;
    auto stableConnection = document().signalBecameStable.connect([&](const Document&) {
        ++stableCalls;
        EXPECT_EQ(document().getObject("PendingRemoval"), nullptr);
        EXPECT_TRUE(document().getMutationReadiness().ready);
    });

    document().recompute();
    stableConnection.disconnect();

    EXPECT_EQ(stableCalls, 1);
    EXPECT_EQ(document().getObject("PendingRemoval"), nullptr);
}

TEST_F(CollaborationAuthorityRemovalTest,
       preparedMutationTargetRequeuesRejectedForeignPendingRemoval)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("PendingRemovalOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int otherStableCalls = 0;
    auto stableConnection = other->signalBecameStable.connect([&](const Document&) {
        ++otherStableCalls;
        EXPECT_TRUE(other->getMutationReadiness().ready);
    });
    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_FALSE(other->getMutationReadiness().ready);
    EXPECT_FALSE(other->canWriteRecoverySnapshot());

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(document().recompute());
    endAtomicPresentationMutationTarget(document());
    EXPECT_EQ(other->getObject("PendingRemoval"), object);
    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_FALSE(other->getMutationReadiness().ready);
    EXPECT_EQ(otherStableCalls, 0);

    document().recompute();

    EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
    EXPECT_FALSE(other->getMutationReadiness().pendingRemoval);
    EXPECT_TRUE(other->getMutationReadiness().ready);
    EXPECT_EQ(otherStableCalls, 1);
    stableConnection.disconnect();
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       recomputeDrainsForeignPendingRemovalAndWakesThatDocument)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("PendingRemovalDrainOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const auto laterName =
        GetApplication().getUniqueDocumentName("ZZPendingRemovalLaterDocument");
    auto* later = GetApplication().newDocument(laterName.c_str());
    ASSERT_NE(later, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int otherStableCalls = 0;
    bool deletionObserved = false;
    bool deletionObservedBlocked = false;
    bool deletionRecoveryBlocked = false;
    bool nestedCommitBusy = false;
    bool activeCommitBusy = false;
    bool laterCommitBusy = false;
    bool deletionCloseRejected = false;
    bool stableCloseRejected = false;
    bool deletionActiveCloseRejected = false;
    bool deletionLaterCloseRejected = false;
    bool stableActiveCloseRejected = false;
    bool stableLaterCloseRejected = false;
    bool concurrentDeletionCloseRejected = false;
    bool deletionSnapshotReadinessBlocked = false;
    int nestedRecomputeResult = -1;
    int activeStableCalls = 0;
    auto activeStableConnection = document().signalBecameStable.connect(
        [&](const Document&) {
            ++activeStableCalls;
            EXPECT_TRUE(document().getMutationReadiness().ready);
        });
    auto deletedConnection = other->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            deletionObserved = true;
            const auto readiness = other->getMutationReadiness();
            deletionObservedBlocked = readiness.pendingRemoval && !readiness.ready;
            deletionRecoveryBlocked = !other->canWriteRecoverySnapshot();
            const auto activeReadiness = document().getMutationReadiness();
            const auto laterReadiness = later->getMutationReadiness();
            deletionSnapshotReadinessBlocked = activeReadiness.recomputing
                && !activeReadiness.ready && laterReadiness.recomputing
                && !laterReadiness.ready;
            nestedRecomputeResult = document().recompute();
            const auto attemptCommit = [](Document& target) {
                CollaborationCompatibilityMutation mutation;
                mutation.scope = CollaborationCompatibilityScope::UnknownModel;
                return target.collaborationService().commitCompatibilityMutation(
                    std::move(mutation), [] {});
            };
            nestedCommitBusy =
                attemptCommit(*other).status == DocumentCommitStatus::Busy;
            activeCommitBusy =
                attemptCommit(document()).status == DocumentCommitStatus::Busy;
            laterCommitBusy =
                attemptCommit(*later).status == DocumentCommitStatus::Busy;
            deletionCloseRejected =
                !GetApplication().closeDocument(otherName.c_str());
            deletionActiveCloseRejected =
                !GetApplication().closeDocument(document().getName());
            deletionLaterCloseRejected =
                !GetApplication().closeDocument(laterName.c_str());
            std::thread concurrentClose([&] {
                concurrentDeletionCloseRejected =
                    !GetApplication().closeDocument(otherName.c_str());
            });
            concurrentClose.join();
        });
    auto stableConnection = other->signalBecameStable.connect([&](const Document&) {
        ++otherStableCalls;
        EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
        EXPECT_TRUE(other->getMutationReadiness().ready);
        EXPECT_TRUE(document().getMutationReadiness().ready);
        EXPECT_TRUE(later->getMutationReadiness().ready);
        stableCloseRejected =
            !GetApplication().closeDocument(otherName.c_str());
        stableActiveCloseRejected =
            !GetApplication().closeDocument(document().getName());
        stableLaterCloseRejected =
            !GetApplication().closeDocument(laterName.c_str());
    });

    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_NO_THROW(document().recompute());

    stableConnection.disconnect();
    activeStableConnection.disconnect();
    deletedConnection.disconnect();
    EXPECT_EQ(otherStableCalls, 1);
    EXPECT_TRUE(deletionObserved);
    EXPECT_TRUE(deletionObservedBlocked);
    EXPECT_TRUE(deletionRecoveryBlocked);
    EXPECT_TRUE(nestedCommitBusy);
    EXPECT_TRUE(activeCommitBusy);
    EXPECT_TRUE(laterCommitBusy);
    EXPECT_TRUE(deletionCloseRejected);
    EXPECT_TRUE(stableCloseRejected);
    EXPECT_TRUE(deletionActiveCloseRejected);
    EXPECT_TRUE(deletionLaterCloseRejected);
    EXPECT_TRUE(stableActiveCloseRejected);
    EXPECT_TRUE(stableLaterCloseRejected);
    EXPECT_TRUE(concurrentDeletionCloseRejected);
    EXPECT_TRUE(deletionSnapshotReadinessBlocked);
    EXPECT_EQ(nestedRecomputeResult, 0);
    EXPECT_EQ(activeStableCalls, 1);
    EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
    EXPECT_TRUE(other->getMutationReadiness().ready);
    GetApplication().closeDocument(otherName.c_str());
    GetApplication().closeDocument(laterName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       queuedPendingRemovalDoesNotPreventOrdinaryDocumentClose)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("QueuedRemovalClose");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(other->getMutationReadiness().pendingRemoval);

    EXPECT_TRUE(GetApplication().closeDocument(otherName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(otherName.c_str()), nullptr);
}

DocumentCommitResult commitStructuralStatus(
    Document& document,
    CollaborationCompatibilityCallback callback)
{
    CollaborationCompatibilityMutation mutation;
    mutation.scope = CollaborationCompatibilityScope::Structural;
    return document.collaborationService().commitCompatibilityMutation(
        std::move(mutation),
        std::move(callback));
}

std::atomic<unsigned int> foreignOwnerReads {0};
std::atomic<const DocumentObject*> foreignOwnerProbe {nullptr};

void countForeignOwnerRead(const DocumentObject* object)
{
    if (object == foreignOwnerProbe.load(std::memory_order_relaxed)) {
        foreignOwnerReads.fetch_add(1, std::memory_order_relaxed);
    }
}

TEST_F(CollaborationAuthorityRemovalTest, removingGroupAdmissionIgnoresForeignBacklinkOwners)
{
    auto* child = document().addObject<DocumentObject>("Child");
    ASSERT_NE(child, nullptr);
    auto* property = child->addDynamicProperty("App::PropertyString", "Extra");
    ASSERT_NE(property, nullptr);
    const auto localPath = Application::getTempFileName() + ".FCStd";
    const auto foreignPath = Application::getTempFileName() + ".FCStd";
    Base::ScopeGuard removeSavedFiles([&] {
        std::error_code error;
        std::filesystem::remove(localPath, error);
        std::filesystem::remove(foreignPath, error);
    });
    ASSERT_TRUE(document().saveAs(localPath.c_str()));
    const auto foreignName = GetApplication().getUniqueDocumentName("removalAdmissionForeign");
    auto* foreign = GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignOwner = foreign->addObject<DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    auto* link = dynamic_cast<PropertyXLink*>(
        foreignOwner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(link, nullptr);
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    ASSERT_NO_THROW(link->setValue(child));
    foreignOwner->setStatus(ObjectStatus::Remove, true);
    Base::ScopeGuard restoreForeignStatus([&] {
        foreignOwner->setStatus(ObjectStatus::Remove, false);
    });

    auto attempt = [&] {
        CollaborationCompatibilityMutation mutation;
        mutation.scope = CollaborationCompatibilityScope::Structural;
        return document().collaborationService().commitCompatibilityMutationWithPolicy(
            std::move(mutation),
            [&] {
                foreignOwnerReads.store(0, std::memory_order_relaxed);
                foreignOwnerProbe.store(foreignOwner, std::memory_order_relaxed);
                Internal::documentObjectGetDocumentTestHook().store(&countForeignOwnerRead);
                Base::ScopeGuard reset([&] {
                    Internal::documentObjectGetDocumentTestHook().store(nullptr);
                    foreignOwnerProbe.store(nullptr, std::memory_order_relaxed);
                });
                property->setStatus(Property::Hidden, true);
            },
            CollaborationCompatibilityRecomputePolicy::Deferred);
    };

    const auto rejected = attempt();
    EXPECT_EQ(rejected.status, DocumentCommitStatus::ApplyFailed) << rejected.message;
    EXPECT_NE(rejected.message.find("kind=Restricted"), std::string::npos) << rejected.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_FALSE(property->testStatus(Property::Hidden));

    auto* group = document().addObject<DocumentObjectGroup>("RemovingGroup");
    ASSERT_NE(group, nullptr);
    ASSERT_FALSE(group->addObject(child).empty());
    group->setStatus(ObjectStatus::Remove, true);
    const auto accepted = attempt();
    group->setStatus(ObjectStatus::Remove, false);
    EXPECT_EQ(accepted.status, DocumentCommitStatus::Committed) << accepted.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_TRUE(property->testStatus(Property::Hidden));
}

TEST_F(CollaborationAuthorityRemovalTest, groundedPlacementAdmissionIgnoresForeignBacklinkOwners)
{
    auto* grounded = document().addObject<DocumentObject>("Grounded");
    ASSERT_NE(grounded, nullptr);
    auto* placement = grounded->addDynamicProperty("App::PropertyPlacement", "Placement");
    ASSERT_NE(placement, nullptr);
    const auto localPath = Application::getTempFileName() + ".FCStd";
    const auto foreignPath = Application::getTempFileName() + ".FCStd";
    Base::ScopeGuard removeSavedFiles([&] {
        std::error_code error;
        std::filesystem::remove(localPath, error);
        std::filesystem::remove(foreignPath, error);
    });
    ASSERT_TRUE(document().saveAs(localPath.c_str()));
    const auto foreignName = GetApplication().getUniqueDocumentName("groundAdmissionForeign");
    auto* foreign = GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignOwner = foreign->addObject<DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    auto* foreignLink = dynamic_cast<PropertyXLink*>(
        foreignOwner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(foreignLink, nullptr);
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    ASSERT_NO_THROW(foreignLink->setValue(grounded));

    auto attempt = [&] {
        CollaborationCompatibilityMutation mutation;
        mutation.scope = CollaborationCompatibilityScope::Structural;
        return document().collaborationService().commitCompatibilityMutationWithPolicy(
            std::move(mutation),
            [&] {
                foreignOwnerReads.store(0, std::memory_order_relaxed);
                foreignOwnerProbe.store(foreignOwner, std::memory_order_relaxed);
                Internal::documentObjectGetDocumentTestHook().store(&countForeignOwnerRead);
                Base::ScopeGuard reset([&] {
                    Internal::documentObjectGetDocumentTestHook().store(nullptr);
                    foreignOwnerProbe.store(nullptr, std::memory_order_relaxed);
                });
                placement->setStatus(Property::ReadOnly, true);
            },
            CollaborationCompatibilityRecomputePolicy::Deferred);
    };

    const auto rejected = attempt();
    EXPECT_EQ(rejected.status, DocumentCommitStatus::ApplyFailed) << rejected.message;
    EXPECT_NE(rejected.message.find("kind=Restricted"), std::string::npos) << rejected.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_FALSE(placement->testStatus(Property::ReadOnly));

    auto* joint = document().addObject<DocumentObject>("GroundedJoint");
    ASSERT_NE(joint, nullptr);
    auto* link = dynamic_cast<PropertyLinkGlobal*>(
        joint->addDynamicProperty("App::PropertyLinkGlobal", "ObjectToGround"));
    ASSERT_NE(link, nullptr);
    link->setValue(grounded);
    const auto accepted = attempt();
    EXPECT_EQ(accepted.status, DocumentCommitStatus::Committed) << accepted.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_TRUE(placement->testStatus(Property::ReadOnly));
}

Property* staticFloat(DocumentObject& object)
{
    auto* property = object.getPropertyByName("Float");
    EXPECT_NE(property, nullptr);
    EXPECT_FALSE(property->testStatus(Property::PropDynamic));
    return property;
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusChangesOutsideACommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    EXPECT_NO_THROW(property->setReadOnly(true));
    EXPECT_TRUE(property->isReadOnly());
    EXPECT_NO_THROW(property->setReadOnly(false));
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusChangesInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_TRUE(property->isReadOnly());
    ASSERT_TRUE(document().undo());
    EXPECT_FALSE(property->isReadOnly());
    ASSERT_TRUE(document().redo());
    EXPECT_TRUE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusRollsBackWhenTheTransactionAborts)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    ASSERT_NE(document().openTransaction("static status"), 0);
    property->setReadOnly(true);
    property->setStatus(Property::Hidden, true);
    ASSERT_TRUE(property->isReadOnly());
    ASSERT_TRUE(property->testStatus(Property::Hidden));
    document().abortTransaction();

    EXPECT_FALSE(property->isReadOnly());
    EXPECT_FALSE(property->testStatus(Property::Hidden));
}

TEST_F(CollaborationAuthorityRemovalTest, abortedCollaborativeCommitRestoresStaticPropertyStatus)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    bool changed = false;
    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
        changed = property->isReadOnly();
        throw std::runtime_error("abort after status");
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("abort after status"), std::string::npos) << result.message;
    EXPECT_TRUE(changed) << result.message;
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, undoOfAValueChangeLeavesALaterStaticStatusChange)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* feature = dynamic_cast<FeatureTest*>(object);
    ASSERT_NE(feature, nullptr);
    const double original = feature->Float.getValue();

    ASSERT_NE(document().openTransaction("value"), 0);
    feature->Float.setValue(original + 4.0);
    document().commitTransaction();
    feature->Float.setReadOnly(true);
    ASSERT_TRUE(feature->Float.isReadOnly());

    ASSERT_TRUE(document().undo());
    EXPECT_DOUBLE_EQ(feature->Float.getValue(), original);
    EXPECT_TRUE(feature->Float.isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, dynamicPropertyStatusStaysRestrictedInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyString", "Extra");
    ASSERT_NE(property, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("kind=Restricted"), std::string::npos) << result.message;
    EXPECT_NE(result.message.find("mutation=propertyStatus"), std::string::npos) << result.message;
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, addingADynamicPropertyStaysRestrictedInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        if (!object->addDynamicProperty("App::PropertyString", "Extra")) {
            throw std::runtime_error("addDynamicProperty returned null");
        }
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("kind=Restricted"), std::string::npos) << result.message;
    EXPECT_EQ(object->getPropertyByName("Extra"), nullptr);
}

}  // namespace
}  // namespace App

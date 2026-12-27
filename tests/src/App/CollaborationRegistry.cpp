// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include "App/Application.h"
#include "App/CollaborationRegistry.h"
#include "App/Document.h"
#include "App/DocumentCollaborationService.h"
#include "App/MainThreadSignal.h"
#include "Base/Exception.h"
#include <src/App/InitApplication.h>

#include <algorithm>
#include <array>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace App;

class CollaborationRegistryTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        addDocument("collaborationRegistry");
    }

    void TearDown() override
    {
        for (auto name = _documentNames.rbegin(); name != _documentNames.rend(); ++name) {
            App::GetApplication().closeDocument(name->c_str());
        }
    }

    Document& document(std::size_t index = 0)
    {
        return *_documents.at(index);
    }

    Document& addDocument(const char* stem)
    {
        auto name = App::GetApplication().getUniqueDocumentName(stem);
        auto* document = App::GetApplication().newDocument(name.c_str(), stem);
        _documentNames.push_back(std::move(name));
        _documents.push_back(document);
        return *document;
    }

private:
    std::vector<std::string> _documentNames;
    std::vector<Document*> _documents;
};

TEST_F(CollaborationRegistryTest, registrationIsIdempotent)
{
    CollaborationRegistry registry;

    const auto first = registry.registerDocument(document());
    const auto second = registry.registerDocument(document());

    EXPECT_EQ(first, second);
    EXPECT_NE(first.instanceId, 0U);
    EXPECT_NE(first.lifecycleEpoch, 0U);
    EXPECT_EQ(first.state, DocumentLifecycleState::Live);
    EXPECT_EQ(registry.identity(document()), first);
    EXPECT_EQ(registry.identity(first.instanceId), first);
}

TEST_F(CollaborationRegistryTest, ordinaryDocumentLookupAndClose)
{
    auto& app = GetApplication();
    auto* first = app.newDocument("registryLookup");
    auto* second = app.newDocument("registryLookup");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const std::string firstName = app.getDocumentName(first);
    const std::string secondName = app.getDocumentName(second);
    EXPECT_NE(firstName, secondName);
    EXPECT_STRNE(first->Label.getValue(), second->Label.getValue());
    EXPECT_EQ(app.getDocument(firstName.c_str()), first);
    EXPECT_EQ(app.getDocument(secondName.c_str()), second);
    app.setActiveDocument(firstName.c_str());
    EXPECT_THROW(app.setActiveDocument("registryMissingDocument"), Base::RuntimeError);
    const auto documents = app.getDocuments();
    EXPECT_NE(std::find(documents.begin(), documents.end(), first), documents.end());
    EXPECT_NE(std::find(documents.begin(), documents.end(), second), documents.end());
    EXPECT_TRUE(app.closeDocument(secondName.c_str()));
    EXPECT_EQ(app.getDocument(secondName.c_str()), nullptr);
    EXPECT_TRUE(app.closeDocument(firstName.c_str()));
    EXPECT_EQ(app.getDocument(firstName.c_str()), nullptr);
}

TEST_F(CollaborationRegistryTest, transactionLockRefusesCloseUntilReleased)
{
    auto& app = GetApplication();
    const std::string name = app.getDocumentName(&document());
    document().lockTransaction();
    EXPECT_FALSE(app.closeDocument(name.c_str()));
    EXPECT_EQ(app.getDocument(name.c_str()), &document());
    document().unlockTransaction();
    EXPECT_TRUE(app.closeDocument(name.c_str()));
    EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
}

TEST_F(CollaborationRegistryTest, closeObserverCanLookUpDocument)
{
    auto& app = GetApplication();
    const std::string name = app.getDocumentName(&document());
    ASSERT_FALSE(MainThreadSignalConfig::hasHooks());
    struct Hooks
    {
        Hooks()
        {
            MainThreadSignalConfig::setHooks(
                [] { return true; },
                [](std::function<void()>&& fn, bool) { fn(); }
            );
        }
        ~Hooks()
        {
            MainThreadSignalConfig::setHooks(nullptr, nullptr);
        }
    } hooks;
    bool called = false;
    fastsignals::scoped_connection observer
        = app.signalBeforeCloseDocumentLifecycleAdmission.connect([&](Document& target) {
              called = true;
              EXPECT_EQ(app.getDocument(name.c_str()), &target);
          });
    EXPECT_TRUE(app.closeDocument(name.c_str()));
    EXPECT_TRUE(called);
    EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
}

TEST_F(CollaborationRegistryTest, temporaryDocumentCanBeLookedUpAndReused)
{
    auto& app = GetApplication();
    DocumentInitFlags flags;
    flags.temporary = true;
    auto* document = app.newDocument("registryTemporary", nullptr, flags);
    ASSERT_NE(document, nullptr);
    EXPECT_EQ(app.newDocument("registryTemporary", nullptr, flags), document);
    EXPECT_TRUE(app.closeDocument("registryTemporary"));
}

TEST_F(CollaborationRegistryTest, closeAllRemovesRegistryEntries)
{
    auto& app = GetApplication();
    const std::string name = app.getDocumentName(&document());
    ASSERT_TRUE(app.closeAllDocuments());
    EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
    EXPECT_TRUE(app.getDocuments().empty());
    auto* reopened = app.newDocument("registryDigits123");
    ASSERT_NE(reopened, nullptr);
    EXPECT_STREQ(reopened->Label.getValue(), "registryDigits123");
    EXPECT_TRUE(app.closeDocument("registryDigits123"));
}

TEST_F(CollaborationRegistryTest, instanceIdsAndEpochsIncreaseMonotonically)
{
    CollaborationRegistry registry;
    auto& secondDocument = addDocument("collaborationRegistrySecond");

    const auto first = registry.registerDocument(document());
    const auto second = registry.registerDocument(secondDocument);
    const auto advanced = registry.advanceEpoch(document());
    const auto closing = registry.markClosing(secondDocument);
    const auto closed = registry.closeDocument(secondDocument);

    ASSERT_TRUE(advanced.has_value());
    ASSERT_TRUE(closing.has_value());
    ASSERT_TRUE(closed.has_value());
    EXPECT_GT(second.instanceId, first.instanceId);
    EXPECT_GT(second.lifecycleEpoch, first.lifecycleEpoch);
    EXPECT_GT(advanced->lifecycleEpoch, second.lifecycleEpoch);
    EXPECT_GT(closing->lifecycleEpoch, advanced->lifecycleEpoch);
    EXPECT_GT(closed->lifecycleEpoch, closing->lifecycleEpoch);
}

TEST_F(CollaborationRegistryTest, validationRejectsStaleEpochsAndNonLiveDocuments)
{
    CollaborationRegistry registry;
    const auto original = registry.registerDocument(document());

    EXPECT_EQ(registry.validate(original.instanceId, original.lifecycleEpoch),
              DocumentIdentityValidation::Valid);
    EXPECT_EQ(registry.validate(0, original.lifecycleEpoch),
              DocumentIdentityValidation::UnknownInstance);

    const auto advanced = registry.advanceEpoch(document());
    ASSERT_TRUE(advanced.has_value());
    EXPECT_EQ(registry.validate(original.instanceId, original.lifecycleEpoch),
              DocumentIdentityValidation::EpochMismatch);
    EXPECT_EQ(registry.validate(advanced->instanceId, advanced->lifecycleEpoch),
              DocumentIdentityValidation::Valid);

    const auto closing = registry.markClosing(document());
    ASSERT_TRUE(closing.has_value());
    EXPECT_EQ(registry.validate(closing->instanceId, closing->lifecycleEpoch),
              DocumentIdentityValidation::NotLive);
    EXPECT_EQ(registry.registerDocument(document()), *closing);
    EXPECT_FALSE(registry.advanceEpoch(document()).has_value());
    EXPECT_FALSE(registry.markClosing(document()).has_value());
}

TEST_F(CollaborationRegistryTest, closeRemovesPointerAndRetainsClosedTombstone)
{
    CollaborationRegistry registry;
    (void)registry.registerDocument(document());

    const auto closed = registry.closeDocument(document());

    ASSERT_TRUE(closed.has_value());
    EXPECT_EQ(closed->state, DocumentLifecycleState::Closed);
    EXPECT_FALSE(registry.identity(document()).has_value());
    EXPECT_EQ(registry.identity(closed->instanceId), closed);
    EXPECT_EQ(registry.validate(closed->instanceId, closed->lifecycleEpoch),
              DocumentIdentityValidation::NotLive);
    EXPECT_FALSE(registry.closeDocument(document()).has_value());
}

TEST_F(CollaborationRegistryTest, tombstoneRetentionIsBoundedAndOldestFirst)
{
    CollaborationRegistry registry(1);
    auto& secondDocument = addDocument("collaborationRegistrySecond");
    const auto first = registry.registerDocument(document());
    const auto second = registry.registerDocument(secondDocument);

    const auto firstClosed = registry.closeDocument(document());
    const auto secondClosed = registry.closeDocument(secondDocument);

    ASSERT_TRUE(firstClosed.has_value());
    ASSERT_TRUE(secondClosed.has_value());
    EXPECT_FALSE(registry.identity(first.instanceId).has_value());
    EXPECT_EQ(registry.validate(first.instanceId, firstClosed->lifecycleEpoch),
              DocumentIdentityValidation::UnknownInstance);
    EXPECT_EQ(registry.identity(second.instanceId), secondClosed);
}

TEST_F(CollaborationRegistryTest, zeroCapacityImmediatelyEvictsClosedIdentity)
{
    CollaborationRegistry registry(0);
    const auto identity = registry.registerDocument(document());

    ASSERT_TRUE(registry.closeDocument(document()).has_value());
    EXPECT_FALSE(registry.identity(identity.instanceId).has_value());
}

TEST_F(CollaborationRegistryTest, registeringReusedPointerCannotReviveOldIdentity)
{
    CollaborationRegistry registry;
    const auto original = registry.registerDocument(document());
    const auto closed = registry.closeDocument(document());
    const auto replacement = registry.registerDocument(document());

    ASSERT_TRUE(closed.has_value());
    EXPECT_GT(replacement.instanceId, original.instanceId);
    EXPECT_GT(replacement.lifecycleEpoch, closed->lifecycleEpoch);
    EXPECT_EQ(replacement.state, DocumentLifecycleState::Live);
    EXPECT_EQ(registry.identity(original.instanceId), closed);
    EXPECT_EQ(registry.validate(original.instanceId, original.lifecycleEpoch),
              DocumentIdentityValidation::EpochMismatch);
    EXPECT_EQ(registry.validate(closed->instanceId, closed->lifecycleEpoch),
              DocumentIdentityValidation::NotLive);
    EXPECT_EQ(registry.validate(replacement.instanceId, replacement.lifecycleEpoch),
              DocumentIdentityValidation::Valid);
}

TEST_F(CollaborationRegistryTest, concurrentCallsPreserveOneIdentityAndUniqueEpochs)
{
    CollaborationRegistry registry;
    constexpr std::size_t threadCount = 12;
    std::array<DocumentIdentity, threadCount> registrations;
    std::vector<std::thread> threads;
    threads.reserve(threadCount);

    for (std::size_t i = 0; i < threadCount; ++i) {
        threads.emplace_back([&, i] {
            registrations[i] = registry.registerDocument(document());
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_TRUE(std::all_of(registrations.begin(), registrations.end(), [&](const auto& identity) {
        return identity == registrations.front();
    }));

    std::array<std::optional<DocumentIdentity>, threadCount> advances;
    threads.clear();
    for (std::size_t i = 0; i < threadCount; ++i) {
        threads.emplace_back([&, i] {
            advances[i] = registry.advanceEpoch(document());
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    std::vector<DocumentLifecycleEpoch> epochs;
    epochs.reserve(threadCount);
    for (const auto& advanced : advances) {
        ASSERT_TRUE(advanced.has_value());
        epochs.push_back(advanced->lifecycleEpoch);
    }
    std::sort(epochs.begin(), epochs.end());
    EXPECT_EQ(std::adjacent_find(epochs.begin(), epochs.end()), epochs.end());
    EXPECT_GT(epochs.front(), registrations.front().lifecycleEpoch);
    EXPECT_EQ(registry.identity(document())->lifecycleEpoch, epochs.back());
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace
{
int registrationFailureStage = -1;
void failRegistrationStage(int stage)
{
    if (stage == registrationFailureStage) {
        throw std::bad_alloc();
    }
}
Document* publishedDuringRegistration = nullptr;
void publishCompetingDocument(int stage)
{
    if (stage == 2) {
        Internal::setDocumentRegistrationTestHook(nullptr);
        publishedDuringRegistration
            = GetApplication().newDocument("registrationNameClaim", "registrationNameClaim");
    }
}
struct RegistrationHookReset
{
    ~RegistrationHookReset()
    {
        Internal::setDocumentRegistrationTestHook(nullptr);
        registrationFailureStage = -1;
        publishedDuringRegistration = nullptr;
    }
};

void captureCreationGate(Document& document, int stage, const char*, void* context)
{
    if (stage == 1) {
        *static_cast<std::shared_ptr<Internal::CollaborationServiceLifetimeGate>*>(context) =
            Internal::documentConstructionGateForTesting(document);
    }
}

template<typename Gate>
void expectCreationReservationReleased(const std::shared_ptr<Gate>& gate)
{
    std::lock_guard lock(gate->mutex);
    if constexpr (requires { gate->creationReservations; }) {
        EXPECT_EQ(gate->creationReservations, 0u);
    }
    EXPECT_TRUE(gate->sealed);
}
}

TEST_F(CollaborationRegistryTest, registrationFailureRollsBackBothIndexesAndCanRetry)
{
    RegistrationHookReset reset;
    for (const int stage : {0, 1}) {
        CollaborationRegistry registry;
        registrationFailureStage = stage;
        Internal::setDocumentRegistrationTestHook(&failRegistrationStage);
        EXPECT_THROW((void)registry.registerDocument(document()), std::bad_alloc);
        Internal::setDocumentRegistrationTestHook(nullptr);
        EXPECT_FALSE(registry.identity(document()));
        const auto retry = registry.registerDocument(document());
        EXPECT_EQ(registry.identity(document()), retry);
        EXPECT_EQ(registry.identity(retry.instanceId), retry);
        EXPECT_TRUE(registry.closeDocument(document()));
    }
}

TEST_F(CollaborationRegistryTest, failedStartupDoesNotPublishDocumentAndCanRetry)
{
    RegistrationHookReset reset;
    auto& app = GetApplication();
    const auto registeredBefore = Internal::documentConstructionLifetimeCountForTesting();
    const auto activeBefore = Internal::documentConstructionActiveLifetimeCountForTesting();
    for (const int stage : {2, 3}) {
        const auto name = app.getUniqueDocumentName("registrationStartupFailure");
        registrationFailureStage = stage;
        Internal::setDocumentRegistrationTestHook(&failRegistrationStage);
        EXPECT_THROW((void)app.newDocument(name.c_str(), name.c_str()), std::bad_alloc);
        Internal::setDocumentRegistrationTestHook(nullptr);
        EXPECT_EQ(app.getDocument(name.c_str()), nullptr);
        EXPECT_EQ(Internal::documentConstructionLifetimeCountForTesting(), registeredBefore);
        EXPECT_EQ(Internal::documentConstructionActiveLifetimeCountForTesting(), activeBefore);
        auto* retry = app.newDocument(name.c_str(), name.c_str());
        ASSERT_NE(retry, nullptr);
        EXPECT_EQ(app.getDocument(name.c_str()), retry);
        EXPECT_TRUE(app.closeDocument(name.c_str()));
        EXPECT_EQ(Internal::documentConstructionLifetimeCountForTesting(), registeredBefore);
        EXPECT_EQ(Internal::documentConstructionActiveLifetimeCountForTesting(), activeBefore);
    }
}

TEST_F(CollaborationRegistryTest, failedPublicationReleasesCreationReservation)
{
    RegistrationHookReset reset;
    auto& app = GetApplication();
    const auto name = app.getUniqueDocumentName("registrationReservationRelease");
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    Internal::setDocumentConstructionTestHook(&captureCreationGate, &gate);
    registrationFailureStage = 3;
    Internal::setDocumentRegistrationTestHook(&failRegistrationStage);
    EXPECT_THROW((void)app.newDocument(name.c_str(), name.c_str()), std::bad_alloc);
    Internal::setDocumentRegistrationTestHook(nullptr);
    Internal::setDocumentConstructionTestHook(nullptr, nullptr);
    ASSERT_TRUE(gate);
    expectCreationReservationReleased(gate);
    auto* retry = app.newDocument(name.c_str(), name.c_str());
    ASSERT_NE(retry, nullptr);
    EXPECT_EQ(app.getDocument(name.c_str()), retry);
    EXPECT_TRUE(app.closeDocument(name.c_str()));
}

TEST_F(CollaborationRegistryTest, publicationRejectsNameClaimedDuringConstruction)
{
    RegistrationHookReset reset;
    auto& app = GetApplication();
    ASSERT_EQ(app.getDocument("registrationNameClaim"), nullptr);
    Internal::setDocumentRegistrationTestHook(&publishCompetingDocument);
    EXPECT_THROW(
        (void)app.newDocument("registrationNameClaim", "registrationNameClaim"),
        Base::RuntimeError
    );
    ASSERT_NE(publishedDuringRegistration, nullptr);
    EXPECT_EQ(app.getDocument("registrationNameClaim"), publishedDuringRegistration);
    EXPECT_TRUE(app.closeDocument("registrationNameClaim"));
}
#endif

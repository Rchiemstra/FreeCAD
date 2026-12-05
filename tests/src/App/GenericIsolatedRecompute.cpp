// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CollaborativeOperation.h>
#include <App/CollaborativeOperationRegistry.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentWouldBlock.h>
#include <App/DocumentObjectGroup.h>
#include <App/Expression.h>
#include <App/FeatureTest.h>
#include <App/GenericIsolatedRecompute.h>
#include <App/GeometryWorkerOperationRegistry.h>
#include <App/Link.h>
#include <App/ObjectIdentifier.h>
#include <App/PropertyLinks.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/Range.h>
#include <App/RecomputeHandle.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <src/App/InitApplication.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace std::chrono_literals;

class GenericIsolatedRecomputeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        App::Internal::ensureGenericIsolatedRecomputeRegistered();
    }

    void SetUp() override
    {
        _documentName =
            App::GetApplication().getUniqueDocumentName("genericIsolatedRecompute");
        _document = App::GetApplication().newDocument(
            _documentName.c_str(), "Generic isolated recompute test");
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_documentName.c_str());
        if (!_otherDocumentName.empty()) {
            App::GetApplication().closeDocument(_otherDocumentName.c_str());
        }
    }

    App::CollaborativeOperationPreparation prepare(
        const std::string& featureName,
        const bool preserveLegacyRevisionSemantics = false)
    {
        App::CollaborativeOperationIntent intent {
            std::string(App::GenericIsolatedRecomputeOperationType),
            {{"feature", featureName}}};
        if (preserveLegacyRevisionSemantics) {
            intent.arguments.emplace("legacy_revision_semantics", "1");
        }
        return App::CollaborativeOperationRegistry::instance().prepare(
            *_document, intent);
    }

    App::Document* createOtherDocument()
    {
        _otherDocumentName =
            App::GetApplication().getUniqueDocumentName("genericRecomputeExternal");
        return App::GetApplication().newDocument(
            _otherDocumentName.c_str(), "External generic recompute test");
    }

    std::string _documentName;
    std::string _otherDocumentName;
    App::Document* _document {nullptr};
};

const App::DocumentRecomputeFeatureRequest& node(
    const App::DocumentRecomputeRequest& request,
    const std::string& name)
{
    const auto found = std::find_if(
        request.features.begin(), request.features.end(), [&](const auto& candidate) {
            return candidate.featureId == name;
        });
    if (found == request.features.end()) {
        throw std::runtime_error("generic recompute plan omitted " + name);
    }
    return *found;
}

// A plain App::FeatureTest subclass with no PROPERTY_HEADER of its own.
// Added through the raw-pointer overload of Document::addObject(), its
// getTypeId() still resolves to App::FeatureTest while its actual RTTI does
// not, so collectClosure()'s recreate-and-compare check treats it as a
// runtime type the worker archive cannot reproduce -- the same trick
// DocumentCollaborationPythonCompatibility.cpp's StructureAddingOnExecuteFeature
// uses, here as a closure *dependency* rather than the target itself.
class UnserializableDependencyFeature final: public App::FeatureTest
{};

class OutgoingProbe final: public App::FeatureTest
{
public:
    bool isAttachedToDocument() const override
    {
        ++attachmentCalls;
        return App::FeatureTest::isAttachedToDocument();
    }
    short mustExecute() const override
    {
        ++mustExecuteCalls;
        if (duringMustExecute) {
            duringMustExecute();
        }
        return App::FeatureTest::mustExecute();
    }
    mutable std::atomic<int> attachmentCalls {0};
    mutable std::atomic<int> mustExecuteCalls {0};
    std::function<void()> duringMustExecute;
};

std::atomic<const App::DocumentObject*> outgoingProbe {nullptr};
std::atomic<int> outgoingDocumentCalls {0};
void countOutgoingDocument(const App::DocumentObject* object)
{
    if (object == outgoingProbe.load()) {
        ++outgoingDocumentCalls;
    }
}

using App::Internal::OutgoingRetirementKind;
using App::Internal::OutgoingRetirementStage;
using App::Internal::OutgoingSnapshotStage;

struct OutgoingRetirementBarrier
{
    OutgoingRetirementBarrier(
        const App::DocumentObject* consumer,
        const App::DocumentObject* target,
        OutgoingRetirementKind kind
    )
        : consumer(consumer)
        , target(target)
        , kind(kind)
    {}

    const App::DocumentObject* consumer;
    const App::DocumentObject* target;
    OutgoingRetirementKind kind;
    std::mutex mutex;
    std::condition_variable changed;
    bool retiring {false};
    bool collecting {false};
    bool captured {false};
    bool contended {false};
    bool acquired {false};
    bool acquiredAfterCapture {false};
    bool writerDone {false};
};

std::atomic<OutgoingRetirementBarrier*> outgoingRetirementBarrier {nullptr};

void pauseOutgoingSnapshot(const App::DocumentObject* object, OutgoingSnapshotStage stage)
{
    auto* barrier = outgoingRetirementBarrier.load();
    if (!barrier || object != barrier->consumer) {
        return;
    }
    std::unique_lock lock(barrier->mutex);
    if (stage == OutgoingSnapshotStage::Captured) {
        barrier->captured = true;
        return;
    }
    barrier->collecting = true;
    barrier->changed.notify_all();
    EXPECT_TRUE(barrier->changed.wait_for(lock, 5s, [&] {
        return barrier->contended || barrier->acquired || barrier->writerDone;
    }));
}

void probeOutgoingRetirement(
    const App::DocumentObject* object,
    OutgoingRetirementKind kind,
    OutgoingRetirementStage stage
)
{
    auto* barrier = outgoingRetirementBarrier.load();
    if (!barrier || object != barrier->target || kind != barrier->kind) {
        return;
    }
    std::unique_lock lock(barrier->mutex);
    if (stage == OutgoingRetirementStage::BeforeLock && !barrier->retiring) {
        barrier->retiring = true;
        barrier->changed.notify_all();
        EXPECT_TRUE(barrier->changed.wait_for(lock, 5s, [&] { return barrier->collecting; }));
    }
    else if (stage == OutgoingRetirementStage::Contended) {
        barrier->contended = true;
    }
    else if (stage == OutgoingRetirementStage::Acquired && !barrier->acquired) {
        barrier->acquired = true;
        barrier->acquiredAfterCapture = barrier->captured;
    }
    barrier->changed.notify_all();
}

constexpr std::uint32_t GenericProtocolMagic = 0x31524947U;
constexpr std::uint32_t GenericProtocolVersion = 2;

void appendProtocolU32(std::vector<std::uint8_t>& bytes, const std::uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffU));
    }
}

void appendProtocolString(std::vector<std::uint8_t>& bytes, const std::string_view value)
{
    appendProtocolU32(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
}

App::GeometryArchive resultArchive(const std::string_view target,
                                   const std::uint32_t status,
                                   const std::string_view diagnostic)
{
    App::GeometryArchive archive;
    std::vector<std::uint8_t> bytes;
    appendProtocolU32(bytes, GenericProtocolMagic);
    appendProtocolU32(bytes, GenericProtocolVersion);
    appendProtocolString(bytes, target);
    appendProtocolU32(bytes, status);
    appendProtocolString(bytes, diagnostic);
    archive.sections.push_back({"recompute.outputs", std::move(bytes)});
    return archive;
}

}  // namespace

TEST_F(GenericIsolatedRecomputeTest,
       workerArchiveRoundTripChangesOnlyDeclaredOutputAndDecodesForApply)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("Column");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("C");
    ASSERT_EQ(feature->Value.getValue(), 0);

    auto preparation = prepare("Column");
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);
    EXPECT_FALSE(preparation.detachedTask);
    EXPECT_EQ(preparation.isolatedTask->request.operationType,
              App::GenericIsolatedRecomputeOperationType);
    ASSERT_EQ(preparation.isolatedTask->inputArchive.sections.size(), 2U);

    const auto output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
        std::string(App::GenericIsolatedRecomputeOperationType),
        preparation.isolatedTask->inputArchive,
        std::stop_token {});
    ASSERT_EQ(output.sections.size(), 1U);
    EXPECT_EQ(output.sections.front().name, "recompute.outputs");

    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);
    EXPECT_TRUE(operation->recomputeOutcomeSucceeded());
    EXPECT_TRUE(operation->recomputeOutcomeDiagnostic().empty());
    EXPECT_FALSE(operation->checkPostcondition(*_document).satisfied);
    operation->apply(*_document);
    EXPECT_EQ(feature->Value.getValue(), App::decodeColumn("C"));
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
    feature->Value.setValue(feature->Value.getValue() + 1);
    EXPECT_FALSE(operation->checkPostcondition(*_document).satisfied);
}

TEST_F(GenericIsolatedRecomputeTest,
       subpathExpressionMarksAndAppliesItsOwningProperty)
{
    auto* feature = _document->addObject<App::FeatureTest>("PlacementExpression");
    ASSERT_NE(feature, nullptr);
    feature->Distance.setValue(23.5);
    feature->setExpression(
        App::ObjectIdentifier::parse(feature, "Placement.Base.x"),
        std::shared_ptr<App::Expression>(App::Expression::parse(feature, "Distance")));
    ASSERT_DOUBLE_EQ(feature->Placement.getValue().getPosition().x, 0.0);

    auto preparation = prepare("PlacementExpression");
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);

    const auto output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
        std::string(App::GenericIsolatedRecomputeOperationType),
        preparation.isolatedTask->inputArchive,
        std::stop_token {});
    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);

    EXPECT_DOUBLE_EQ(feature->Placement.getValue().getPosition().x, 0.0);
    operation->apply(*_document);
    EXPECT_DOUBLE_EQ(feature->Placement.getValue().getPosition().x, 23.5);
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
}

TEST_F(GenericIsolatedRecomputeTest,
       workerFailureReturnsStructuredArchiveAndNarrowsAuthorizedEffects)
{
    auto* feature = _document->addObject<App::FeatureTestException>("FailureFeature");
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->isValid());

    auto preparation = prepare("FailureFeature", true);
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);
    ASSERT_TRUE(preparation.isolatedTask->decodePublicationEffects);

    App::GeometryArchive output;
    EXPECT_NO_THROW(
        output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
            std::string(App::GenericIsolatedRecomputeOperationType),
            preparation.isolatedTask->inputArchive,
            std::stop_token {}));
    ASSERT_EQ(output.sections.size(), 1U);
    EXPECT_EQ(output.sections.front().name, "recompute.outputs");
    EXPECT_TRUE(feature->isValid())
        << "detached failure execution must not mutate the live feature";

    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);
    EXPECT_FALSE(operation->recomputeOutcomeSucceeded());
    EXPECT_FALSE(operation->recomputeOutcomeDiagnostic().empty());

    const auto effects =
        preparation.isolatedTask->decodePublicationEffects(output);
    ASSERT_EQ(effects.size(), 2U);
    const auto modelKey = App::DocumentRevisionKey::objectModel("FailureFeature");
    const auto unknownKey = App::DocumentRevisionKey::unknownModelMutation();
    const auto model = std::ranges::find(
        effects, modelKey, &App::DocumentRevisionPublicationRequest::key);
    const auto unknown = std::ranges::find(
        effects, unknownKey, &App::DocumentRevisionPublicationRequest::key);
    ASSERT_NE(model, effects.end());
    ASSERT_NE(unknown, effects.end());
    EXPECT_EQ(model->revisionDelta, 1U);
    EXPECT_EQ(unknown->revisionDelta, 1U);
    EXPECT_EQ(std::ranges::find_if(effects, [](const auto& effect) {
                  return effect.key.kind == App::DocumentRevisionKind::ObjectProperty;
              }),
              effects.end());
}

TEST_F(GenericIsolatedRecomputeTest,
       touchedNoRecomputeStorageUsesLightweightBookkeepingUnlessForced)
{
    auto* storage = _document->addObject<App::DocumentObject>("NoRecomputeStorage");
    ASSERT_NE(storage, nullptr);
    auto* value = dynamic_cast<App::PropertyInteger*>(storage->addDynamicProperty(
        "App::PropertyInteger", "Value", "Data", "", App::Prop_NoRecompute));
    ASSERT_NE(value, nullptr);
    value->setValue(17);
    ASSERT_TRUE(storage->isTouched());
    ASSERT_EQ(storage->mustRecompute(), 0);

    auto preparation = prepare("NoRecomputeStorage");
    EXPECT_EQ(preparation.policy, App::PreparationPolicy::DetachedInProcess);
    EXPECT_EQ(preparation.isolatedTask, nullptr);
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_NE(operation, nullptr);
    EXPECT_FALSE(operation->checkPostcondition(*_document).satisfied);
    operation->apply(*_document);
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
    EXPECT_EQ(value->getValue(), 17);
    EXPECT_FALSE(storage->isTouched());
    EXPECT_EQ(storage->mustRecompute(), 0);

    value->setValue(18);
    App::CollaborativeOperationIntent forcedIntent {
        std::string(App::GenericIsolatedRecomputeOperationType),
        {{"feature", "NoRecomputeStorage"}, {"force_execution", "1"}}};
    auto forced = App::CollaborativeOperationRegistry::instance().prepare(
        *_document, forcedIntent);
    EXPECT_EQ(forced.policy, App::PreparationPolicy::IsolatedProcess);
    EXPECT_NE(forced.isolatedTask, nullptr);
    EXPECT_FALSE(forced.detachedTask);
}

TEST_F(GenericIsolatedRecomputeTest,
       plainExternalAppLinkUsesNarrowEnforceOnlyBookkeeping)
{
    auto* other = createOtherDocument();
    ASSERT_NE(other, nullptr);
    auto* source = other->addObject<App::FeatureTest>("Source");
    ASSERT_NE(source, nullptr);
    source->purgeTouched();
    _document->FileName.setValue(
        App::Application::getTempFileName("generic-link-owner.FCStd"));
    other->FileName.setValue(
        App::Application::getTempFileName("generic-link-source.FCStd"));

    auto* link = _document->addObject<App::Link>("ExternalLink");
    ASSERT_NE(link, nullptr);
    link->LinkedObject.setValue(source);
    ASSERT_TRUE(link->isTouched());
    ASSERT_EQ(link->mustExecute(), 0);
    ASSERT_TRUE(link->mustRecompute());

    auto preparation = prepare("ExternalLink");
    EXPECT_EQ(preparation.policy, App::PreparationPolicy::DetachedInProcess);
    EXPECT_EQ(preparation.isolatedTask, nullptr);
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_NE(operation, nullptr);
    operation->apply(*_document);
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
    EXPECT_EQ(link->LinkedObject.getValue(), source);
    EXPECT_FALSE(link->isTouched());
    EXPECT_FALSE(link->mustRecompute());
}

TEST_F(GenericIsolatedRecomputeTest,
       plainSameDocumentAppLinkUsesNarrowEnforceOnlyBookkeeping)
{
    auto* source = _document->addObject<App::FeatureTest>("Source");
    ASSERT_NE(source, nullptr);
    source->purgeTouched();

    auto* link = _document->addObject<App::Link>("LocalLink");
    ASSERT_NE(link, nullptr);
    link->LinkedObject.setValue(source);
    ASSERT_TRUE(link->isTouched());
    ASSERT_EQ(link->mustExecute(), 0);
    ASSERT_TRUE(link->mustRecompute());

    const int recomputed = _document->recompute({link});
    EXPECT_EQ(recomputed, 1)
        << (_document->getErrorDescription(link)
                ? _document->getErrorDescription(link)
                : "no recompute diagnostic");
    EXPECT_EQ(link->LinkedObject.getValue(), source);
    EXPECT_FALSE(link->isTouched());
    EXPECT_FALSE(link->mustRecompute());
    EXPECT_TRUE(link->isValid());
}

TEST_F(GenericIsolatedRecomputeTest,
       nullProxyFeaturePythonHoldingOnlySafeExternalLinkUsesBookkeeping)
{
    auto* other = createOtherDocument();
    ASSERT_NE(other, nullptr);
    auto* source = other->addObject<App::FeatureTest>("Source");
    ASSERT_NE(source, nullptr);
    source->purgeTouched();
    _document->FileName.setValue(
        App::Application::getTempFileName("generic-holder-owner.FCStd"));
    other->FileName.setValue(
        App::Application::getTempFileName("generic-holder-source.FCStd"));

    auto* link = _document->addObject<App::Link>("ExternalLink");
    ASSERT_NE(link, nullptr);
    link->LinkedObject.setValue(source);
    auto linkPreparation = prepare("ExternalLink");
    ASSERT_TRUE(linkPreparation.detachedTask);
    auto linkOperation = linkPreparation.detachedTask(std::stop_token {});
    ASSERT_NE(linkOperation, nullptr);
    linkOperation->apply(*_document);

    auto* holder = _document->addObject("App::FeaturePython", "Holder");
    ASSERT_NE(holder, nullptr);
    auto* support = dynamic_cast<App::PropertyLink*>(holder->addDynamicProperty(
        "App::PropertyLink", "Support", "Data"));
    ASSERT_NE(support, nullptr);
    support->setValue(link);
    ASSERT_TRUE(holder->mustExecute());

    auto preparation = prepare("Holder");
    EXPECT_EQ(preparation.policy, App::PreparationPolicy::DetachedInProcess);
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_NE(operation, nullptr);
    operation->apply(*_document);
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
    EXPECT_EQ(support->getValue(), link);
    EXPECT_FALSE(holder->mustRecompute());
}

TEST_F(GenericIsolatedRecomputeTest,
       malformedStatusAndEmptyFailureDiagnosticAreRejectedByTrustedDecoders)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("Column");
    ASSERT_NE(feature, nullptr);
    auto preparation = prepare("Column", true);
    ASSERT_NE(preparation.isolatedTask, nullptr);
    ASSERT_TRUE(preparation.isolatedTask->decodePublicationEffects);

    const auto malformedStatus = resultArchive("Column", 2, "invalid status");
    EXPECT_THROW(
        static_cast<void>(preparation.isolatedTask->decodeResult(malformedStatus)),
        std::invalid_argument);
    EXPECT_THROW(
        static_cast<void>(
            preparation.isolatedTask->decodePublicationEffects(malformedStatus)),
        std::invalid_argument);

    const auto emptyFailure = resultArchive("Column", 0, {});
    EXPECT_THROW(
        static_cast<void>(preparation.isolatedTask->decodeResult(emptyFailure)),
        std::invalid_argument);
    EXPECT_THROW(
        static_cast<void>(
            preparation.isolatedTask->decodePublicationEffects(emptyFailure)),
        std::invalid_argument);
}

TEST_F(GenericIsolatedRecomputeTest,
       semanticEqualityIgnoresNormalizedNonOutputStateAndPublishesOnlyOutputs)
{
    auto* feature = _document->addObject<App::FeatureTest>("SemanticFeature");
    ASSERT_NE(feature, nullptr);
    feature->Angle.setValue(17.25);
    feature->Integer.setValue(1729);
    feature->String.setValue("archive-normalized baseline");

    ASSERT_TRUE(feature->isOutputProperty(&feature->ExecCount));
    ASSERT_TRUE(feature->isOutputProperty(&feature->ExecResult));
    ASSERT_FALSE(feature->isOutputProperty(&feature->Angle));
    ASSERT_FALSE(feature->isOutputProperty(&feature->Integer));
    ASSERT_FALSE(feature->isOutputProperty(&feature->String));
    ASSERT_EQ(feature->ExecCount.getValue(), 0);
    ASSERT_EQ(feature->ExecResult.getStrValue(), "empty");
    const double angleBefore = feature->Angle.getValue();
    const long integerBefore = feature->Integer.getValue();
    const std::string stringBefore = feature->String.getStrValue();

    auto preparation = prepare("SemanticFeature");
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);

    const auto output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
        std::string(App::GenericIsolatedRecomputeOperationType),
        preparation.isolatedTask->inputArchive,
        std::stop_token {});
    ASSERT_EQ(output.sections.size(), 1U);
    EXPECT_EQ(output.sections.front().name, "recompute.outputs");

    // Detached execution must not leak state into the live document before apply.
    EXPECT_EQ(feature->ExecCount.getValue(), 0);
    EXPECT_EQ(feature->ExecResult.getStrValue(), "empty");
    EXPECT_DOUBLE_EQ(feature->Angle.getValue(), angleBefore);
    EXPECT_EQ(feature->Integer.getValue(), integerBefore);
    EXPECT_EQ(feature->String.getStrValue(), stringBefore);

    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);
    operation->apply(*_document);

    EXPECT_EQ(feature->ExecCount.getValue(), 1);
    EXPECT_EQ(feature->ExecResult.getStrValue(), "Exec");
    EXPECT_DOUBLE_EQ(feature->Angle.getValue(), angleBefore);
    EXPECT_EQ(feature->Integer.getValue(), integerBefore);
    EXPECT_EQ(feature->String.getStrValue(), stringBefore);
    const auto postcondition = operation->checkPostcondition(*_document);
    EXPECT_TRUE(postcondition.satisfied) << postcondition.message;
}

TEST_F(GenericIsolatedRecomputeTest,
       configuredPartialLinkBaselineIsNotAnExecuteSideEffect)
{
    auto* feature = _document->addObject<App::FeatureTest>("PartialLinkBaseline");
    ASSERT_NE(feature, nullptr);
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        feature->addDynamicProperty("App::PropertyXLinkSubList",
                                    "ConfiguredLinks",
                                    "Test",
                                    "Configured non-output link property",
                                    App::Prop_NoRecompute));
    ASSERT_NE(links, nullptr);
    links->setAllowPartial(true);

    auto preparation = prepare("PartialLinkBaseline");
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);

    App::GeometryArchive output;
    EXPECT_NO_THROW(
        output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
            std::string(App::GenericIsolatedRecomputeOperationType),
            preparation.isolatedTask->inputArchive,
            std::stop_token {}));
    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);
    operation->apply(*_document);
    EXPECT_EQ(links->getSize(), 0);
    EXPECT_TRUE(feature->isValid());
    EXPECT_FALSE(feature->mustRecompute());
}

TEST_F(GenericIsolatedRecomputeTest,
       workerSnapshotComparesSameDocumentLinkPropertiesWithoutDetachedOwners)
{
    auto* source = _document->addObject<App::FeatureTest>("Source");
    auto* link = _document->addObject<App::Link>("LocalLink");
    auto* target = _document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(link, nullptr);
    ASSERT_NE(target, nullptr);
    source->purgeTouched();
    link->LinkedObject.setValue(source);
    link->purgeTouched();
    target->Source1.setValue(link);

    auto preparation = prepare("Target");
    ASSERT_EQ(preparation.policy, App::PreparationPolicy::IsolatedProcess);
    ASSERT_NE(preparation.isolatedTask, nullptr);

    App::GeometryArchive output;
    EXPECT_NO_THROW(
        output = App::Internal::GeometryWorkerOperationRegistry::instance().execute(
            std::string(App::GenericIsolatedRecomputeOperationType),
            preparation.isolatedTask->inputArchive,
            std::stop_token {}));
    auto operation = preparation.isolatedTask->decodeResult(output);
    ASSERT_NE(operation, nullptr);
    operation->apply(*_document);
    EXPECT_EQ(link->LinkedObject.getValue(), source);
    EXPECT_TRUE(target->isValid());
    EXPECT_FALSE(target->mustRecompute());
}

TEST_F(GenericIsolatedRecomputeTest,
       documentFeatureFacadeUsesTheProductionFreeCADCmdBackend)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("ProcessColumn");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("D");
    ASSERT_EQ(feature->Value.getValue(), 0);

    const bool recomputed = feature->recomputeFeature(false);
    EXPECT_TRUE(recomputed)
        << (_document->getErrorDescription(feature)
                ? _document->getErrorDescription(feature)
                : "no recompute diagnostic");
    EXPECT_EQ(feature->Value.getValue(), App::decodeColumn("D"));
    EXPECT_FALSE(feature->mustRecompute());
    EXPECT_TRUE(feature->isValid());
}

TEST_F(GenericIsolatedRecomputeTest,
       recursivePlanCapturesTheTransitiveGraphInDependencyOrder)
{
    auto* source = _document->addObject<App::FeatureTest>("Source");
    auto* middle = _document->addObject<App::FeatureTest>("Middle");
    auto* leaf = _document->addObject<App::FeatureTest>("Leaf");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(leaf, nullptr);
    middle->Source1.setValue(source);
    leaf->Source1.setValue(middle);

    const auto request = App::Internal::makeGenericIsolatedRecomputeRequest(
        *_document, *source, true);

    ASSERT_EQ(request.features.size(), 3U);
    EXPECT_EQ(node(request, "Source").dependencies,
              std::vector<std::string> {});
    EXPECT_EQ(node(request, "Middle").dependencies,
              std::vector<std::string> {"Source"});
    EXPECT_EQ(node(request, "Leaf").dependencies,
              std::vector<std::string> {"Middle"});
    for (const auto& feature : request.features) {
        EXPECT_EQ(feature.intent.operationType,
                  App::GenericIsolatedRecomputeOperationType);
        EXPECT_EQ(feature.intent.arguments.at("feature"), feature.featureId);
    }
}

TEST_F(GenericIsolatedRecomputeTest,
       cycleRepairKeepsEveryDependencyDownstreamOfTheCycle)
{
    // Z_Group <-> Z_Source is the cycle; C_First -> B_Middle -> A_Result hangs
    // off it, acyclic. Alphabetical order is the reverse of dependency order,
    // so the coordinator's name-ordered ready scan runs A_Result first if the
    // edges are lost.
    auto* group = _document->addObject<App::FeatureTest>("Z_Group");
    auto* source = _document->addObject<App::FeatureTest>("Z_Source");
    auto* first = _document->addObject<App::FeatureTest>("C_First");
    auto* middle = _document->addObject<App::FeatureTest>("B_Middle");
    auto* result = _document->addObject<App::FeatureTest>("A_Result");
    ASSERT_NE(result, nullptr);
    group->Source1.setValue(source);
    source->Source1.setValue(group);   // closes the cycle
    first->Source1.setValue(source);
    middle->Source1.setValue(first);
    result->Source1.setValue(middle);

    const auto request = App::Internal::makeGenericIsolatedRecomputeRequest(
        *_document,
        {group, source, first, middle, result},
        "cycle repair test",
        "cycle-repair:");

    ASSERT_EQ(request.features.size(), 5U);
    // Inside the cycle: relaxed, so the plan is submittable at all.
    EXPECT_TRUE(node(request, "Z_Group").dependencies.empty());
    EXPECT_TRUE(node(request, "Z_Source").dependencies.empty());
    // Downstream of the cycle: every edge intact, including the one that
    // reaches back into the cyclic component.
    EXPECT_EQ(node(request, "C_First").dependencies,
              std::vector<std::string> {"Z_Source"});
    EXPECT_EQ(node(request, "B_Middle").dependencies,
              std::vector<std::string> {"C_First"});
    EXPECT_EQ(node(request, "A_Result").dependencies,
              std::vector<std::string> {"B_Middle"});
}

TEST_F(GenericIsolatedRecomputeTest,
       aFailureInsideTheCycleBlocksItsDownstreamConsumersInOrder)
{
    auto* group = _document->addObject<App::FeatureTest>("Z_Group");
    auto* source = _document->addObject<App::FeatureTest>("Z_Source");
    auto* first = _document->addObject<App::FeatureTest>("C_First");
    auto* middle = _document->addObject<App::FeatureTest>("B_Middle");
    auto* result = _document->addObject<App::FeatureTest>("A_Result");
    ASSERT_NE(result, nullptr);
    group->Source1.setValue(source);
    source->Source1.setValue(group);
    first->Source1.setValue(source);
    middle->Source1.setValue(first);
    result->Source1.setValue(middle);
    first->ExceptionType.setValue(2);   // C_First raises

    for (auto* object : {group, source, first, middle, result}) {
        object->touch();
    }
    auto handle = _document->recomputeAsync({group, source, first, middle, result});
    const auto snapshot = handle->wait(120s);
    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;

    const auto state = [&snapshot](const std::string& name) {
        const auto found = std::ranges::find(
            snapshot.features, name,
            &App::DocumentRecomputeFeatureSnapshot::featureId);
        EXPECT_NE(found, snapshot.features.end()) << name;
        return found->state;
    };

    EXPECT_EQ(state("C_First"), App::DocumentRecomputeFeatureState::Failed);
    // The whole downstream chain is held back, not run against stale inputs.
    EXPECT_EQ(state("B_Middle"), App::DocumentRecomputeFeatureState::Blocked);
    EXPECT_EQ(state("A_Result"), App::DocumentRecomputeFeatureState::Blocked);
    EXPECT_EQ(result->ExecCount.getValue(), 0);
    EXPECT_EQ(middle->ExecCount.getValue(), 0);
}

TEST_F(GenericIsolatedRecomputeTest,
       malformedIntentUnknownFeatureAndMalformedWorkerPayloadFailClosed)
{
    auto* feature = _document->addObject<App::FeatureTestColumn>("Column");
    ASSERT_NE(feature, nullptr);
    feature->Column.setValue("B");
    auto& registry = App::CollaborativeOperationRegistry::instance();

    EXPECT_THROW(
        static_cast<void>(registry.prepare(
            *_document,
            {std::string(App::GenericIsolatedRecomputeOperationType), {}})),
        std::invalid_argument);
    EXPECT_THROW(
        static_cast<void>(registry.prepare(
            *_document,
            {std::string(App::GenericIsolatedRecomputeOperationType),
             {{"feature", "Missing"}}})),
        std::invalid_argument);
    EXPECT_THROW(
        static_cast<void>(registry.prepare(
            *_document,
            {std::string(App::GenericIsolatedRecomputeOperationType),
             {{"feature", "Column"}, {"unexpected", "value"}}})),
        std::invalid_argument);

    auto preparation = prepare("Column");
    ASSERT_NE(preparation.isolatedTask, nullptr);
    auto malformed = preparation.isolatedTask->inputArchive;
    const auto parameter = std::find_if(
        malformed.sections.begin(), malformed.sections.end(), [](const auto& section) {
            return section.name == "recompute.params";
        });
    ASSERT_NE(parameter, malformed.sections.end());
    parameter->bytes.push_back(0xffU);
    EXPECT_THROW(
        static_cast<void>(
            App::Internal::GeometryWorkerOperationRegistry::instance().execute(
                std::string(App::GenericIsolatedRecomputeOperationType),
                malformed,
                std::stop_token {})),
        std::invalid_argument);
}

TEST_F(GenericIsolatedRecomputeTest, outgoingPlanningSkipsForeignTargets)
{
    auto* consumer = _document->addObject<App::FeatureTest>("Consumer");
    auto* local = _document->addObject<App::FeatureTest>("Local");
    auto* other = createOtherDocument();
    auto* foreign = new OutgoingProbe;
    other->addObject(foreign, "Foreign");
    _document->FileName.setValue(App::Application::getTempFileName("outgoing-owner.FCStd"));
    other->FileName.setValue(App::Application::getTempFileName("outgoing-foreign.FCStd"));
    auto* externalLink = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "External")
    );
    auto* localLink = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "LocalLink")
    );
    auto* externalList = dynamic_cast<App::PropertyXLinkSubList*>(
        consumer->addDynamicProperty("App::PropertyXLinkSubList", "ExternalList")
    );
    ASSERT_NE(externalLink, nullptr);
    ASSERT_NE(localLink, nullptr);
    ASSERT_NE(externalList, nullptr);
    externalLink->setValue(foreign);
    localLink->setValue(local);
    externalList->setValues({foreign});
    auto* appLink = _document->addObject<App::Link>("ForeignAppLink");
    ASSERT_NE(appLink, nullptr);
    appLink->LinkedObject.setValue(foreign);
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/General"
    );
    const bool previous = preferences->GetBool("FineGrainedRecompute", true);
    struct Guard
    {
        ParameterGrp::handle preferences;
        bool previous;
        ~Guard()
        {
            App::Internal::documentObjectGetDocumentTestHook().store(nullptr);
            outgoingProbe = nullptr;
            preferences->SetBool("FineGrainedRecompute", previous);
        }
    } guard {preferences, previous};
    outgoingProbe = foreign;
    App::Internal::documentObjectGetDocumentTestHook().store(&countOutgoingDocument);
    for (bool fine : {false, true}) {
        SCOPED_TRACE(fine);
        preferences->SetBool("FineGrainedRecompute", fine);
        _document->purgeTouched();
        for (int options : {0, static_cast<int>(App::Document::DepNoXLinked)}) {
            SCOPED_TRACE(options);
            foreign->attachmentCalls = 0;
            outgoingDocumentCalls = 0;
            auto handle = _document->recomputeAsync({consumer}, false, options);
            ASSERT_NE(handle, nullptr);
            EXPECT_EQ(foreign->attachmentCalls.load(), 0);
            EXPECT_EQ(outgoingDocumentCalls.load(), 0);
        }
        ASSERT_FALSE(_document->isTouched());
        for (int options : {0, static_cast<int>(App::Document::DepNoXLinked)}) {
            SCOPED_TRACE(options);
            std::mutex mutex;
            std::condition_variable changed;
            bool executing = false;
            bool closeChecked = false;
            bool closeAdmitted = false;
            bool submissionReturned = false;
            foreign->mustExecuteCalls = 0;
            foreign->duringMustExecute = [&] {
                std::unique_lock lock(mutex);
                executing = true;
                changed.notify_all();
                EXPECT_TRUE(changed.wait_for(lock, 5s, [&] { return closeChecked; }));
            };
            // If close overtakes mustExecute in a failing build, pause it
            // before deletion so the test reports the race without a UAF.
            auto preDelete = App::GetApplication().signalDeleteDocument.connect(
                [&](const App::Document& closing) {
                    if (&closing == other) {
                        std::unique_lock lock(mutex);
                        closeAdmitted = true;
                        closeChecked = true;
                        changed.notify_all();
                        EXPECT_TRUE(changed.wait_for(lock, 5s, [&] { return submissionReturned; }));
                    }
                }
            );
            std::optional<Base::PyGILStateRelease> releaseGil;
            if (PyGILState_Check()) {
                releaseGil.emplace();
            }
            std::jthread closer([&] {
                {
                    std::unique_lock lock(mutex);
                    if (!changed.wait_for(lock, 5s, [&] { return executing; })) {
                        return;
                    }
                }
                App::GetApplication().closeDocument(_otherDocumentName.c_str());
                std::lock_guard lock(mutex);
                closeChecked = true;
                changed.notify_all();
            });
            std::unique_ptr<App::RecomputeHandle> handle;
            EXPECT_NO_THROW(handle = _document->recomputeAsync({appLink}, false, options));
            {
                std::lock_guard lock(mutex);
                submissionReturned = true;
                changed.notify_all();
            }
            closer.join();
            preDelete.disconnect();
            ASSERT_FALSE(closeAdmitted);
            foreign->duringMustExecute = {};
            ASSERT_NE(handle, nullptr);
            EXPECT_TRUE(closeChecked);
            EXPECT_EQ(foreign->mustExecuteCalls.load(), 1);
            EXPECT_TRUE(handle->status().features.empty());
        }
        _document->setStatus(App::Document::PartialDoc, true);
        foreign->attachmentCalls = 0;
        foreign->mustExecuteCalls = 0;
        outgoingDocumentCalls = 0;
        auto partial = _document->recomputeAsync({consumer});
        _document->setStatus(App::Document::PartialDoc, false);
        ASSERT_NE(partial, nullptr);
        EXPECT_EQ(foreign->attachmentCalls.load(), 0);
        EXPECT_EQ(foreign->mustExecuteCalls.load(), 0);
        EXPECT_EQ(outgoingDocumentCalls.load(), 0);

        foreign->attachmentCalls = 0;
        outgoingDocumentCalls = 0;
        const auto request = App::Internal::makeGenericIsolatedRecomputeRequest(
            *_document,
            std::vector<App::DocumentObject*> {consumer, local},
            "test",
            "test"
        );
        EXPECT_EQ(foreign->attachmentCalls.load(), 0);
        EXPECT_EQ(outgoingDocumentCalls.load(), 0);
        EXPECT_EQ(node(request, "Consumer").dependencies, std::vector<std::string> {"Local"});
    }
}

TEST_F(GenericIsolatedRecomputeTest, outgoingPlanningSerializesForeignRetirement)
{
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/General"
    );
    const bool previous = preferences->GetBool("FineGrainedRecompute", true);
    struct Guard
    {
        ParameterGrp::handle preferences;
        bool previous;
        ~Guard()
        {
            App::Internal::outgoingSnapshotTestHook().store(nullptr);
            App::Internal::outgoingRetirementTestHook().store(nullptr);
            outgoingRetirementBarrier = nullptr;
            preferences->SetBool("FineGrainedRecompute", previous);
        }
    } guard {preferences, previous};
    _document->FileName.setValue(App::Application::getTempFileName("outgoing-owner.FCStd"));

    for (bool fine : {false, true}) {
        SCOPED_TRACE(fine);
        preferences->SetBool("FineGrainedRecompute", fine);
        for (const std::string kind : {"single", "list", "expression"}) {
            SCOPED_TRACE(kind);
            auto* consumer = _document->addObject<App::FeatureTest>("Consumer");
            auto* local = _document->addObject<App::FeatureTest>("Local");
            consumer->Source1.setValue(local);
            auto* other = createOtherDocument();
            other->FileName.setValue(App::Application::getTempFileName("outgoing-foreign.FCStd"));
            auto* target = other->addObject<App::FeatureTest>("Foreign");

            if (kind == "single") {
                auto* link = dynamic_cast<App::PropertyXLink*>(
                    consumer->addDynamicProperty("App::PropertyXLink", "External")
                );
                ASSERT_NE(link, nullptr);
                link->setValue(target);
            }
            else if (kind == "list") {
                auto* list = dynamic_cast<App::PropertyXLinkSubList*>(
                    consumer->addDynamicProperty("App::PropertyXLinkSubList", "External")
                );
                ASSERT_NE(list, nullptr);
                list->setValues({target});
            }
            else {
                consumer->setExpression(
                    App::ObjectIdentifier::parse(consumer, "Float"),
                    App::Expression::parse(consumer, _otherDocumentName + "#Foreign.Float")
                );
            }
            const auto links = consumer->getOutList(0);
            ASSERT_NE(std::ranges::find(links, target), links.end());
            if (fine) {
                const auto edges = consumer->getOutListProp(0);
                EXPECT_TRUE(std::ranges::any_of(edges, [&](const auto& edge) {
                    return edge.toObj == target;
                }));
            }
            const std::string localName = local->getNameInDocument();
            const std::string consumerName = consumer->getNameInDocument();
            OutgoingRetirementBarrier barrier {
                consumer,
                target,
                kind == "expression" ? OutgoingRetirementKind::ContainerDependencies
                                     : OutgoingRetirementKind::LinkTarget
            };
            outgoingRetirementBarrier = &barrier;
            App::Internal::outgoingSnapshotTestHook().store(&pauseOutgoingSnapshot);
            App::Internal::outgoingRetirementTestHook().store(&probeOutgoingRetirement);

            std::optional<Base::PyGILStateRelease> releaseGil;
            if (PyGILState_Check()) {
                releaseGil.emplace();
            }
            bool closed = false;
            std::jthread writer([&] {
                closed = App::GetApplication().closeDocument(_otherDocumentName.c_str());
                std::lock_guard lock(barrier.mutex);
                barrier.writerDone = true;
                barrier.changed.notify_all();
            });
            {
                std::unique_lock lock(barrier.mutex);
                EXPECT_TRUE(barrier.changed.wait_for(lock, 5s, [&] {
                    return barrier.retiring || barrier.writerDone;
                }));
            }
            const auto request = App::Internal::makeGenericIsolatedRecomputeRequest(
                *_document,
                std::vector<App::DocumentObject*> {consumer, local},
                "test",
                "test"
            );
            writer.join();
            outgoingRetirementBarrier = nullptr;
            EXPECT_TRUE(closed);
            EXPECT_TRUE(barrier.contended);
            EXPECT_TRUE(barrier.acquired);
            EXPECT_TRUE(barrier.acquiredAfterCapture);
            EXPECT_EQ(node(request, consumerName).dependencies, std::vector<std::string> {localName});
            ASSERT_TRUE(closed);
        }
    }
}

TEST_F(GenericIsolatedRecomputeTest, outgoingPlanningRefusesForeignBridgeDuringOwnerEdit)
{
    auto* consumer = _document->addObject<App::FeatureTest>("Consumer");
    auto* local = _document->addObject<App::FeatureTest>("Local");
    auto* other = createOtherDocument();
    auto* bridge = other->addObject<App::FeatureTest>("Bridge");
    _document->FileName.setValue(App::Application::getTempFileName("outgoing-owner.FCStd"));
    other->FileName.setValue(App::Application::getTempFileName("outgoing-bridge.FCStd"));
    auto* outgoing = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "Outgoing")
    );
    auto* returning = dynamic_cast<App::PropertyXLinkSubList*>(
        bridge->addDynamicProperty("App::PropertyXLinkSubList", "Returning")
    );
    ASSERT_NE(outgoing, nullptr);
    ASSERT_NE(returning, nullptr);
    outgoing->setValue(bridge);
    returning->setValues({local});
    _document->purgeTouched();
    other->purgeTouched();

    std::mutex mutex;
    std::condition_variable changed;
    bool editing = false;
    bool resume = false;
    auto connection = bridge->signalBeforeChange.connect([&](const App::DocumentObject&,
                                                             const App::Property& property) {
        if (&property == returning) {
            std::unique_lock lock(mutex);
            editing = true;
            changed.notify_all();
            EXPECT_TRUE(changed.wait_for(lock, 5s, [&] { return resume; }));
        }
    });
    auto edit = other->executionLane()->postToOwner([&] {
        returning->setValues(std::vector<App::DocumentObject*> {});
    });
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(changed.wait_for(lock, 5s, [&] { return editing; }));
    }
    EXPECT_THROW(static_cast<void>(_document->recomputeAsync({consumer})), App::DocumentWouldBlock);
    {
        std::lock_guard lock(mutex);
        resume = true;
        changed.notify_all();
    }
    edit.get();
    connection.disconnect();
    EXPECT_NO_THROW(static_cast<void>(_document->recomputeAsync({consumer})));
}

TEST_F(GenericIsolatedRecomputeTest, outgoingPlanningPreservesCrossDocumentReachability)
{
    auto* consumer = _document->addObject<App::FeatureTest>("Consumer");
    auto* local = _document->addObject<App::FeatureTest>("Local");
    auto* other = createOtherDocument();
    auto* bridge = other->addObject<App::FeatureTest>("Bridge");
    _document->FileName.setValue(App::Application::getTempFileName("outgoing-owner.FCStd"));
    other->FileName.setValue(App::Application::getTempFileName("outgoing-bridge.FCStd"));
    auto* outgoing = dynamic_cast<App::PropertyXLink*>(
        consumer->addDynamicProperty("App::PropertyXLink", "Outgoing")
    );
    auto* returning = dynamic_cast<App::PropertyXLink*>(
        bridge->addDynamicProperty("App::PropertyXLink", "Returning")
    );
    ASSERT_NE(outgoing, nullptr);
    ASSERT_NE(returning, nullptr);
    outgoing->setValue(bridge);
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/General"
    );
    const bool previous = preferences->GetBool("FineGrainedRecompute", true);
    for (bool fine : {false, true}) {
        SCOPED_TRACE(fine);
        preferences->SetBool("FineGrainedRecompute", fine);
        returning->setValue(local);
        _document->purgeTouched();
        other->purgeTouched();
        local->touch();

        auto localOnly = _document->recomputeAsync({consumer}, false, App::Document::DepNoXLinked);
        ASSERT_NE(localOnly, nullptr);
        EXPECT_TRUE(localOnly->status().features.empty());

        auto crossDocument = _document->recomputeAsync({consumer});
        ASSERT_NE(crossDocument, nullptr);
        std::vector<std::string> scheduled;
        for (const auto& feature : crossDocument->status().features) {
            scheduled.push_back(feature.featureId);
        }
        std::ranges::sort(scheduled);
        // The dirty local object also schedules its downstream consumer.
        EXPECT_EQ(scheduled, (std::vector<std::string> {"Consumer", "Local"}));
        EXPECT_TRUE(crossDocument->cancel());

        returning->setValue(consumer);
        EXPECT_THROW(
            static_cast<void>(_document->recomputeAsync({consumer}, false, App::Document::DepNoCycle)),
            Base::BadGraphError
        );
        EXPECT_NO_THROW(
            static_cast<void>(_document->recomputeAsync(
                {consumer},
                false,
                App::Document::DepNoCycle | App::Document::DepNoXLinked
            ))
        );
        returning->setValue(nullptr);
    }
    preferences->SetBool("FineGrainedRecompute", previous);
}

TEST_F(GenericIsolatedRecomputeTest,
       crossDocumentClosureIsRejectedAndUnoptedPythonFeatureRunsInProcess)
{
    auto* target = _document->addObject<App::FeatureTestColumn>("CrossDocument");
    ASSERT_NE(target, nullptr);
    auto* other = createOtherDocument();
    ASSERT_NE(other, nullptr);
    auto* external = other->addObject<App::FeatureTest>("External");
    ASSERT_NE(external, nullptr);
    _document->FileName.setValue(
        App::Application::getTempFileName("generic-recompute-owner.FCStd"));
    other->FileName.setValue(
        App::Application::getTempFileName("generic-recompute-external.FCStd"));
    auto* externalLink = dynamic_cast<App::PropertyXLink*>(
        target->addDynamicProperty("App::PropertyXLink", "ExternalSource"));
    ASSERT_NE(externalLink, nullptr);
    try {
        externalLink->setValue(external);
    }
    catch (const Base::Exception& error) {
        FAIL() << "cross-document test setup failed: " << error.what();
    }
    catch (const std::exception& error) {
        FAIL() << "cross-document test setup failed: " << error.what();
    }
    catch (...) {
        FAIL() << "cross-document test setup failed with an unknown exception";
    }

    EXPECT_THROW(static_cast<void>(prepare("CrossDocument")), std::invalid_argument);

    // A scripted feature's execute() lives in a Python proxy that the worker
    // archive cannot carry, so it never opts into isolated execution. Refusing
    // the request leaves it permanently touched and invalid, so it is prepared
    // as an owner-thread execution inside the coordinator commit boundary
    // instead of being rejected.
    auto* python = _document->addObject("App::FeaturePython", "PythonFeature");
    ASSERT_NE(python, nullptr);
    EXPECT_FALSE(python->canRecomputeOnWorker());
    auto preparation = prepare("PythonFeature");
    EXPECT_EQ(preparation.policy, App::PreparationPolicy::DetachedInProcess);
    EXPECT_EQ(preparation.isolatedTask, nullptr);
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_NE(operation, nullptr);
    // The execution itself stays gated on the commit boundary: applying it
    // outside an owner-thread prepared commit is refused, not run.
    EXPECT_THROW(operation->apply(*_document), Base::Exception);
}

TEST_F(GenericIsolatedRecomputeTest,
       optedInTargetWithAnUnoptedDependencyFallsBackToOwnerThreadExecution)
{
    // Holder opts in, but the scripted feature it groups does not -- exactly
    // the JointGroup/GroundedJoint shape from the Assembly workbench. Before
    // the fix, prepareGenericRecompute() picks the worker venue from Holder's
    // own opt-in alone and collectClosure() then throws for UnoptedDependency,
    // permanently failing the node instead of falling back to the owner
    // thread the way the target-level opt-out already does.
    auto* dependency = _document->addObject("App::FeaturePython", "UnoptedDependency");
    ASSERT_NE(dependency, nullptr);
    EXPECT_FALSE(dependency->canRecomputeOnWorker());

    auto* holder = _document->addObject<App::DocumentObjectGroup>("Holder");
    ASSERT_NE(holder, nullptr);
    EXPECT_FALSE(holder->addObject(dependency).empty());
    EXPECT_TRUE(holder->canRecomputeOnWorker());
    // Purging the touch keeps the bookkeeping-only short-circuit at :1691 out
    // of the way, so control is guaranteed to reach the closure probe instead
    // of returning early for an unrelated reason.
    holder->purgeTouched();

    auto preparation = prepare("Holder");
    EXPECT_EQ(preparation.policy, App::PreparationPolicy::DetachedInProcess);
    EXPECT_EQ(preparation.isolatedTask, nullptr);  // owner-thread venue, not the worker
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_NE(operation, nullptr);
    // Still gated on the commit boundary rather than executed here, exactly
    // like the un-opted target case above.
    EXPECT_THROW(operation->apply(*_document), Base::Exception);
}

TEST_F(GenericIsolatedRecomputeTest,
       optedInDependencyWithUnserializableRuntimeTypeStillFailsClosed)
{
    // Guard against over-fixing: closureOptsIntoWorkerExecution() asks only
    // "did every closure member opt into worker execution". A dependency
    // whose actual runtime type collectClosure() cannot reproduce in the
    // worker must still fail the preparation instead of being waved through
    // to the owner-thread fallback merely because it opted in.
    auto* dependency = new UnserializableDependencyFeature;
    _document->addObject(dependency, "UnserializableDependency");
    EXPECT_TRUE(dependency->canRecomputeOnWorker());

    auto* target = _document->addObject<App::FeatureTestColumn>("OptedInTarget");
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyLink*>(
        target->addDynamicProperty("App::PropertyLink", "DependencySource"));
    ASSERT_NE(link, nullptr);
    link->setValue(dependency);

    EXPECT_THROW(static_cast<void>(prepare("OptedInTarget")), std::invalid_argument);
}

TEST_F(GenericIsolatedRecomputeTest,
       structuralAndPythonOutputPropertiesAreRejectedBeforePublication)
{
    auto* structural = _document->addObject<App::FeatureTestColumn>("StructuralOutput");
    ASSERT_NE(structural, nullptr);
    ASSERT_NE(structural->addDynamicProperty("App::PropertyXLink",
                                             "ResultLink",
                                             "Test",
                                             "Rejected structural output",
                                             App::Prop_Output),
              nullptr);
    EXPECT_THROW(static_cast<void>(prepare("StructuralOutput")),
                 std::invalid_argument);

    auto* python = _document->addObject<App::FeatureTestColumn>("PythonOutput");
    ASSERT_NE(python, nullptr);
    ASSERT_NE(python->addDynamicProperty("App::PropertyPythonObject",
                                         "ResultPython",
                                         "Test",
                                         "Rejected Python output",
                                         App::Prop_Output),
              nullptr);
    EXPECT_THROW(static_cast<void>(prepare("PythonOutput")),
                 std::invalid_argument);
}

TEST_F(GenericIsolatedRecomputeTest,
       archiveEqualityIgnoresTheZipStampButStillSeesASameSizePayloadChange)
{
    auto* feature = _document->addObject<App::FeatureTest>("ArchiveProbe");
    ASSERT_NE(feature, nullptr);
    auto* payload =
        dynamic_cast<App::PropertyString*>(feature->getPropertyByName("String"));
    ASSERT_NE(payload, nullptr);
    payload->setValue("payload-A");

    std::ostringstream first(std::ios::out | std::ios::binary);
    payload->dumpToStream(first, 1);
    const std::string firstArchive = first.str();

    // Persistence dumps can have deterministic timestamps. Forge a two-second
    // difference in both copies of this single entry's DOS modification time
    // instead of depending on the wall clock or the writer's timestamp policy.
    ASSERT_EQ(firstArchive.substr(0, 4), std::string("PK\x03\x04", 4));
    const auto directory = firstArchive.find(std::string("PK\x01\x02", 4));
    ASSERT_NE(directory, std::string::npos);
    ASSERT_GE(firstArchive.size() - directory, 46U);
    std::string secondArchive = firstArchive;
    secondArchive[10] ^= 1;  // local file header: low bit is two seconds
    secondArchive[directory + 12] ^= 1;  // central directory: same timestamp

    ASSERT_NE(firstArchive, secondArchive)
        << "raw archives did not differ; the test never exercised the boundary";
    const auto canonicalFirst =
        App::Internal::canonicalRecomputeArchiveContents(firstArchive);
    const auto canonicalSecond =
        App::Internal::canonicalRecomputeArchiveContents(secondArchive);
    EXPECT_EQ(canonicalFirst, canonicalSecond);
    EXPECT_NE(secondArchive, canonicalSecond)
        << "the forged timestamp must actually be normalized";

    // A payload change of identical length is still a change.
    payload->setValue("payload-B");
    std::ostringstream changed(std::ios::out | std::ios::binary);
    payload->dumpToStream(changed, 1);
    ASSERT_EQ(firstArchive.size(), changed.str().size());
    EXPECT_NE(canonicalFirst,
              App::Internal::canonicalRecomputeArchiveContents(changed.str()));

    // Unwalkable input falls back to raw bytes rather than collapsing to
    // equal -- the guard against the canonicalizer failing open.
    EXPECT_EQ(App::Internal::canonicalRecomputeArchiveContents("not-a-zip"),
              std::string("not-a-zip"));
    EXPECT_NE(App::Internal::canonicalRecomputeArchiveContents("not-a-zip"),
              App::Internal::canonicalRecomputeArchiveContents("not-a-zap"));
}

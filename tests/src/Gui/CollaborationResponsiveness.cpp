// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QAbstractSpinBox>
#include <QLineEdit>
#include <QSpinBox>
#include <Gui/propertyeditor/PropertyEditor.h>
#include <QProgressBar>
#include <QTimer>
#include <QtTest/QTest>

#include <Inventor/SoRenderManager.h>
#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Inventor/sensors/SoNodeSensor.h>

#include <App/Application.h>
#include <App/CollaborativeOperationRegistry.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentPresentationBoundary.h>
#include <App/DocumentRevisionIndex.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/MutationClassification.h>
#include <App/PropertyLinks.h>
#include <App/RecoverySnapshot.h>
#include <App/RecoveryAdmission.h>
#include <Gui/DocumentExecutionIngress.h>
#ifdef FREECAD_TEST_PART_CAPTURE_CACHE
#include <Mod/Part/Gui/DocumentRecomputeIngress.h>
#endif
#include "CollaborationGuiTestHelpers.h"
#include <src/TimeScale.h>
#include <App/private/CollaborativeOperationRegistryInternal.h>
#include <Gui/Application.h>
#include <Gui/ApplicationPy.h>
#include <Base/Interpreter.h>
#include <Gui/Camera.h>
#include <Gui/Command.h>
#include <Gui/Document.h>
#include <Gui/DocumentPresentationCache.h>
#include <Gui/DocumentPresentationCapture.h>
#include <Gui/MainWindow.h>
#include <Gui/PresentationApplyScheduler.h>
#include <Gui/Selection/Selection.h>
#include <Gui/Tree.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>
#include <Gui/ViewProvider.h>
#include <Gui/ViewProviderDocumentObject.h>
#include <Gui/View.h>
#include <src/App/InitApplication.h>

#include <Base/Exception.h>
#include <QScopeGuard>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace
{

constexpr std::string_view ResponsiveOperationType =
    "Gui.Test.DetachedResponsivenessAcceptance";

class PreparationGate
{
public:
    [[nodiscard]] bool enter(std::stop_token stopToken)
    {
        std::unique_lock lock(_mutex);
        _entered = true;
        _changed.notify_all();
        _changed.wait(lock, stopToken, [this] { return _released; });
        return !stopToken.stop_requested();
    }

    [[nodiscard]] bool waitUntilEntered(std::chrono::milliseconds timeout = 2s)
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, timeout, [this] { return _entered; });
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
    bool _entered {false};
    bool _released {false};
};

class GateStore
{
public:
    static std::string add(const std::shared_ptr<PreparationGate>& gate)
    {
        const auto sequence = NextSequence.fetch_add(1, std::memory_order_relaxed);
        std::string token = "gui-responsiveness-" + std::to_string(sequence);
        std::lock_guard lock(Mutex);
        Gates.emplace(token, gate);
        return token;
    }

    static std::shared_ptr<PreparationGate> find(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        const auto found = Gates.find(token);
        return found == Gates.end() ? nullptr : found->second;
    }

    static void remove(const std::string& token)
    {
        std::lock_guard lock(Mutex);
        Gates.erase(token);
    }

private:
    static inline std::atomic_uint64_t NextSequence {1};
    static inline std::mutex Mutex;
    static inline std::unordered_map<std::string, std::shared_ptr<PreparationGate>> Gates;
};

class GateScenario final
{
public:
    GateScenario()
        : gate(std::make_shared<PreparationGate>())
        , token(GateStore::add(gate))
    {}

    ~GateScenario()
    {
        gate->release();
        GateStore::remove(token);
    }

    GateScenario(const GateScenario&) = delete;
    GateScenario& operator=(const GateScenario&) = delete;

    std::shared_ptr<PreparationGate> gate;
    std::string token;
};

class LivePresentationProbe final: public Gui::ViewProviderDocumentObject
{
public:
    std::function<void()> refresh;

protected:
    void updateData(const App::Property* property) override
    {
        if (getObject() && property == &getObject()->Label && refresh) {
            // Clear before invoking: the probe's App write can notify this
            // provider recursively, and must not start a second attempt.
            auto callback = std::exchange(refresh, {});
            callback();
        }
        Gui::ViewProviderDocumentObject::updateData(property);
    }
};

class PendingRecomputeProbe final: public App::DocumentObject
{
public:
    mutable unsigned int probes {0};

    short mustExecute() const override
    {
        ++probes;
        return 1;
    }
};

class OwnerAdmissionAttempt final
{
public:
    OwnerAdmissionAttempt(App::Document& document, const std::atomic_bool& refreshing)
        : _document(document)
        , _refreshing(refreshing)
        , _worker([this] { run(); })
    {}

    ~OwnerAdmissionAttempt()
    {
        releaseAndJoin();
    }

    bool startAndWait()
    {
        std::unique_lock lock(_mutex);
        _start = true;
        _changed.notify_all();
        // A watchdog only: both successful admission and an explicit Busy
        // refusal complete this handshake. A timeout always fails the test.
        return _changed.wait_for(lock, 5s, [this] { return _attemptFinished; });
    }

    void release()
    {
        std::lock_guard lock(_mutex);
        _release = true;
        _changed.notify_all();
    }

    void releaseAndJoin()
    {
        release();
        if (_worker.joinable()) {
            _worker.join();
        }
    }

    bool accepted {false};
    bool acceptedDuringRefresh {false};
    std::string rejection;
    std::exception_ptr failure;

private:
    void run()
    {
        try {
            {
                std::unique_lock lock(_mutex);
                _changed.wait(lock, [this] { return _start || _release; });
                if (!_start) {
                    return;
                }
            }
            auto* lane = _document.executionLane();
            if (!lane) {
                throw std::runtime_error("presentation probe requires a document owner lane");
            }
            lane->dispatchToOwner([this] {
                try {
                    App::beginAtomicPresentationMutationTarget(_document);
                    accepted = true;
                    acceptedDuringRefresh = _refreshing.load(std::memory_order_acquire);
                }
                catch (const Base::Exception& error) {
                    rejection = error.what();
                }
                const auto endAdmission = qScopeGuard([this] {
                    if (accepted) {
                        App::endAtomicPresentationMutationTarget(_document);
                    }
                });
                std::unique_lock lock(_mutex);
                _attemptFinished = true;
                _changed.notify_all();
                _changed.wait(lock, [this] { return _release; });
            });
        }
        catch (...) {
            std::lock_guard lock(_mutex);
            failure = std::current_exception();
            _attemptFinished = true;
            _changed.notify_all();
        }
    }

    App::Document& _document;
    const std::atomic_bool& _refreshing;
    std::mutex _mutex;
    std::condition_variable _changed;
    bool _start {false};
    bool _release {false};
    bool _attemptFinished {false};
    std::thread _worker;
};

class ResponsiveOperation final: public App::CollaborativeOperation
{
public:
    ResponsiveOperation(std::string targetName,
                        std::string targetIdentity,
                        std::string value)
        : _targetName(std::move(targetName))
        , _targetIdentity(std::move(targetIdentity))
        , _value(std::move(value))
    {}

    [[nodiscard]] std::string_view typeId() const noexcept override
    {
        return ResponsiveOperationType;
    }

    void apply(App::Document& document) const override
    {
        auto* target = document.getObject(_targetName.c_str());
        if (!target
            || document.collaborationObjectIdentity(*target) != _targetIdentity) {
            throw std::runtime_error("responsiveness target became stale");
        }
        target->Label.setValue(_value);
    }

    [[nodiscard]] App::CollaborativePostconditionResult
    checkPostcondition(const App::Document& document) const override
    {
        const auto* target = document.getObject(_targetName.c_str());
        return {target
                    && document.collaborationObjectIdentity(*target) == _targetIdentity
                    && target->Label.getStrValue() == _value,
                "responsive detached edit must apply its captured value"};
    }

private:
    const std::string _targetName;
    const std::string _targetIdentity;
    const std::string _value;
};

void ensureResponsivenessAdapterRegistered()
{
    static std::once_flag once;
    std::call_once(once, [] {
        static_cast<void>(App::Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(ResponsiveOperationType),
            [](const App::Document& document,
               const App::CollaborativeOperationIntent& intent) {
                const auto& sourceName = intent.arguments.at("source");
                const auto& targetName = intent.arguments.at("target");
                const auto& scenarioToken = intent.arguments.at("scenario");
                const auto* source = document.getObject(sourceName.c_str());
                const auto* target = document.getObject(targetName.c_str());
                auto gate = GateStore::find(scenarioToken);
                if (!source || !target || !gate) {
                    throw std::invalid_argument("invalid GUI responsiveness scenario");
                }

                const std::string targetIdentity =
                    document.collaborationObjectIdentity(*target);
                const std::string value = source->Label.getStrValue() + "/detached";
                App::CollaborativeOperationPreparation::DetachedTask task =
                    [targetName,
                     targetIdentity,
                     value,
                     gate = std::move(gate)](std::stop_token stopToken) {
                        if (!gate->enter(stopToken)) {
                            throw std::runtime_error(
                                "GUI responsiveness preparation cancelled");
                        }
                        return std::make_unique<const ResponsiveOperation>(
                            targetName, targetIdentity, value);
                    };

                return App::CollaborativeOperationPreparation {
                    {App::DocumentRevisionKey::objectExistence(sourceName),
                     App::DocumentRevisionKey::objectModel(sourceName),
                     App::DocumentRevisionKey::objectStructure(sourceName),
                     App::DocumentRevisionKey::objectExistence(targetName),
                     App::DocumentRevisionKey::objectStructure(targetName),
                     App::DocumentRevisionKey::unknownModelMutation()},
                    {App::DocumentRevisionKey::objectModel(targetName)},
                    {{App::DocumentRevisionKey::objectModel(targetName), targetIdentity}},
                    std::move(task)};
            }));
    });
}

void initializeHeadlessGui()
{
    if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    static int argc = 1;
    static char executable[] = "Gui_tests_run";
    static char* argv[] = {executable, nullptr};
    if (!QApplication::instance()) {
        new QApplication(argc, argv);
    }

    tests::initApplication();
    if (!Gui::Application::Instance) {
        Gui::Application::initApplication();
        Gui::Application::initOpenInventor();
        new Gui::Application(true);
    }
    if (!Gui::MainWindow::getInstance()) {
        new Gui::MainWindow();
    }
}

bool terminal(App::PreparedEditExecutionStatus status)
{
    return status == App::PreparedEditExecutionStatus::Completed
        || status == App::PreparedEditExecutionStatus::Cancelled
        || status == App::PreparedEditExecutionStatus::Failed;
}

std::optional<App::PreparedEditExecutionSnapshot> waitForTerminal(
    App::DocumentCollaborationService& service,
    App::PreparedEditExecutionId executionId,
    std::chrono::milliseconds timeout = 2s)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        auto status = service.preparedEditStatus(executionId);
        if (status && terminal(status->status)) {
            return status;
        }
        std::this_thread::sleep_for(1ms);
    }
    return std::nullopt;
}

class CollaborationResponsivenessTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        initializeHeadlessGui();
        ensureResponsivenessAdapterRegistered();
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        _documentName =
            App::GetApplication().getUniqueDocumentName("collaborationResponsive");
        _document = App::GetApplication().newDocument(
            _documentName.c_str(), "GUI responsiveness acceptance", flags);
        ASSERT_NE(_document, nullptr);
        _source = _document->addObject("App::FeatureTest", "Source");
        _target = _document->addObject("App::FeatureTest", "Target");
        ASSERT_NE(_source, nullptr);
        ASSERT_NE(_target, nullptr);
        _source->Label.setValue("Source-before");
        _target->Label.setValue("Target-before");
        Gui::Test::recomputeWithoutBlockingGui(
            *_document, "gui-responsiveness-setup-recompute");
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);
        _session = _document->collaborationService().beginEditSession("gui-actor");
    }

    void TearDown() override
    {
        if (_document && App::GetApplication().getDocument(_documentName.c_str())) {
            App::GetApplication().closeDocument(_documentName.c_str());
            QApplication::processEvents();
        }
    }

    auto blockRecomputeUntilReleased()
    {
        App::FeatureTestAsyncBlocker::resetBlocker();
        // Drain the owner's work even if an assertion fails before the explicit release.
        return qScopeGuard([this] {
            App::FeatureTestAsyncBlocker::releaseBlocker();
            EXPECT_TRUE(QTest::qWaitFor([this] {
                return !Gui::documentExecutionLaneBusy(*_document);
            }, 5000));
        });
    }

    LivePresentationProbe* addLivePresentationProbe()
    {
        // DocumentObject has no default GUI provider, so this document can
        // take ownership of the probe without replacing an existing provider.
        auto* object = _document->addObject("App::DocumentObject", "RefreshProbe");
        if (!object) {
            return nullptr;
        }
        auto provider = std::make_unique<LivePresentationProbe>();
        provider->attach(object);
        _guiDocument->addViewProvider(provider.get());
        auto* result = provider.release();  // The GUI document owns the provider.
        Gui::Test::recomputeWithoutBlockingGui(*_document, "presentation-probe-setup");
        QApplication::processEvents();
        return result;
    }

    App::Document* _document {nullptr};
    App::DocumentObject* _source {nullptr};
    App::DocumentObject* _target {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::EditSession _session {"placeholder", "placeholder", 1};
    std::string _documentName;
};

}  // namespace

#ifdef FREECAD_TEST_PART_CAPTURE_CACHE
TEST_F(CollaborationResponsivenessTest, partRecomputeRejectsDetachedObject)
{
    App::FeatureTest detached;
    ASSERT_EQ(detached.getDocument(), nullptr);
    const auto outcome = PartGui::trySubmitDocumentRecompute(detached);
    EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Unsupported);
    EXPECT_EQ(outcome.commandId, 0U);
}

TEST_F(CollaborationResponsivenessTest, partRecomputeRejectsTransactionRetainedObject)
{
    ASSERT_TRUE(_source->isAttachedToDocument());
    ASSERT_EQ(_source->getDocument(), _document);
    const auto transaction = _document->openTransaction("Remove recompute target");
    ASSERT_NE(transaction, 0);
    ASSERT_EQ(_document->getBookedTransactionID(), transaction);
    _document->removeObject(_source->getNameInDocument());
    ASSERT_FALSE(_document->isTransactionEmpty());
    // The open undo transaction owns this removed object until committed or undone.
    ASSERT_FALSE(_source->isAttachedToDocument());
    ASSERT_EQ(_source->getDocument(), _document);
    const auto outcome = PartGui::trySubmitDocumentRecompute(*_source);
    EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Unsupported);
    EXPECT_EQ(outcome.commandId, 0U);
    _document->commitTransaction();
}

TEST_F(CollaborationResponsivenessTest, partRecomputeAttachedObjectPreservesSelection)
{
    auto* selected = dynamic_cast<App::FeatureTest*>(_source);
    auto* other = dynamic_cast<App::FeatureTest*>(_target);
    ASSERT_NE(selected, nullptr);
    ASSERT_NE(other, nullptr);
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    ASSERT_FALSE(selected->isTouched());
    ASSERT_FALSE(other->isTouched());
    const auto selectedBefore = selected->ExecCount.getValue();
    const auto otherBefore = other->ExecCount.getValue();

    const auto outcome = PartGui::trySubmitDocumentRecompute(*selected, true);
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    ASSERT_NE(outcome.commandId, 0U);
    App::DocumentCommandHandle handle(outcome.commandId, _document->executionHandle().identity());
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(30s);
    auto snapshot = handle.status();
    while ((!snapshot.terminal() || !lane->isIdle())
           && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
        snapshot = handle.status();
    }
    ASSERT_TRUE(snapshot.terminal()) << "Part recompute did not finish before timeout";
    ASSERT_TRUE(lane->isIdle());
    ASSERT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(selected->ExecCount.getValue(), selectedBefore + 1);
    EXPECT_EQ(other->ExecCount.getValue(), otherBefore);
}
#endif

TEST_F(CollaborationResponsivenessTest, recomputeCommandPreservesRequestForce)
{
    for (const bool force : {true, false}) {
        SCOPED_TRACE(force);
        Gui::DocumentRecomputeSubmitRequest request;
        request.force = force;
        const auto command = Gui::makeDocumentRecomputeCommand(*_document, request);
        ASSERT_TRUE(command.recompute.has_value());
        EXPECT_EQ(command.recompute->force, request.force);
    }
}

TEST_F(CollaborationResponsivenessTest, slowPropertyEditShowsProgressUntilCompletion)
{
    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    auto* blocker = _document->addObject<App::FeatureTestAsyncBlocker>("SlowFeature");
    ASSERT_NE(blocker, nullptr);
    const auto release = blockRecomputeUntilReleased();
    blocker->touch();
    const auto value = Gui::copyPropertyValueFromPythonRhs(_source->Label, "'Edited'");
    ASSERT_TRUE(value);
    const auto outcome = Gui::submitDocumentPropertyEdit(
        *_document, {{_document->collaborationObjectIdentity(*_source), "Label", *value}},
        "Edit label", true);
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    const auto findBar = [window] {
        return window->findChild<QProgressBar*>(QStringLiteral("documentCommandProgress"));
    };
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return App::FeatureTestAsyncBlocker::waitUntilStarted(0ms) && findBar();
    }, 5000));
    EXPECT_EQ(findBar()->minimum(), 0);
    EXPECT_EQ(findBar()->maximum(), 0);
    EXPECT_FALSE(findBar()->parentWidget()->isHidden());
    EXPECT_EQ(QApplication::activeModalWidget(), nullptr);
    App::FeatureTestAsyncBlocker::releaseBlocker();
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return !Gui::documentExecutionLaneBusy(*_document) && !findBar();
    }, 5000));
    EXPECT_EQ(_source->Label.getStrValue(), "Edited");
}

TEST_F(CollaborationResponsivenessTest, propertyEditKeepsEnumerationChoices)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(_source);
    ASSERT_NE(feature, nullptr);
    auto* custom = dynamic_cast<App::PropertyEnumeration*>(
        _source->addDynamicProperty("App::PropertyEnumeration", "Size"));
    ASSERT_NE(custom, nullptr);
    custom->setEnums(std::vector<std::string> {"1/4 in", "3/8\"", "5/8 in"});

    const auto edit = [this](App::PropertyEnumeration& property, const std::string& choice) {
        SCOPED_TRACE(property.getName());
        const auto choices = property.getEnumVector();
        const bool isCustom = property.getEnum().isCustom();
        const auto value = Gui::copyPropertyValueFromPythonRhs(property, "'" + choice + "'");
        ASSERT_TRUE(value);
        const auto outcome = Gui::submitDocumentPropertyEdit(
            *_document,
            {{_document->collaborationObjectIdentity(*_source), property.getName(), *value}});
        ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return !Gui::documentExecutionLaneBusy(*_document);
        }, 5000));
        EXPECT_STREQ(property.getValueAsString(), choice.c_str());
        EXPECT_EQ(property.getEnumVector(), choices);
        EXPECT_EQ(property.getEnum().isCustom(), isCustom);
    };
    ASSERT_FALSE(feature->Enum.getEnum().isCustom());
    edit(feature->Enum, "Two");
    edit(*custom, "3/8\"");

    EXPECT_FALSE(Gui::copyPropertyValueFromPythonRhs(feature->Enum, "'Unknown'"));
    EXPECT_FALSE(Gui::copyPropertyValueFromPythonRhs(*custom, "'Unknown'"));
}

TEST_F(CollaborationResponsivenessTest, propertyEditChecksUnitOfQuantity)
{
    auto* length = dynamic_cast<App::PropertyQuantity*>(
        _source->addDynamicProperty("App::PropertyQuantity", "Diameter"));
    ASSERT_NE(length, nullptr);
    length->setUnit(Base::Unit::Length);

    EXPECT_FALSE(Gui::copyPropertyValueFromPythonRhs(*length, "'2 deg'"));
    const auto value = Gui::copyPropertyValueFromPythonRhs(*length, "'2 mm'");
    ASSERT_TRUE(value);
    const auto outcome = Gui::submitDocumentPropertyEdit(
        *_document, {{_document->collaborationObjectIdentity(*_source), "Diameter", *value}});
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return !Gui::documentExecutionLaneBusy(*_document);
    }, 5000));
    EXPECT_DOUBLE_EQ(length->getValue(), 2.0);
    EXPECT_EQ(length->getUnit(), Base::Unit::Length);
}

TEST_F(CollaborationResponsivenessTest, propertyEditKeepsNegativeLengths)
{
    static const App::PropertyLength::Constraints limits {-10.0, 10.0, 1.0};
    auto* offset = dynamic_cast<App::PropertyLength*>(
        _source->addDynamicProperty("App::PropertyLength", "Offset"));
    auto* length = dynamic_cast<App::PropertyLength*>(
        _source->addDynamicProperty("App::PropertyLength", "Length"));
    ASSERT_NE(offset, nullptr);
    ASSERT_NE(length, nullptr);
    offset->setConstraints(&limits);
    length->setConstraints(nullptr);

    const auto signedValue = Gui::copyPropertyValueFromPythonRhs(*offset, "'-5 mm'");
    const auto unlimitedValue = Gui::copyPropertyValueFromPythonRhs(*length, "'-5 mm'");
    ASSERT_TRUE(signedValue);
    ASSERT_TRUE(unlimitedValue);
    const auto identity = _document->collaborationObjectIdentity(*_source);
    const auto outcome = Gui::submitDocumentPropertyEdit(
        *_document, {{identity, "Offset", *signedValue}, {identity, "Length", *unlimitedValue}});
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return !Gui::documentExecutionLaneBusy(*_document);
    }, 5000));
    EXPECT_DOUBLE_EQ(offset->getValue(), -5.0);
    EXPECT_DOUBLE_EQ(length->getValue(), -5.0);
}

TEST_F(CollaborationResponsivenessTest, propertyEditUsesNumericConstraints)
{
    auto* percent = dynamic_cast<App::PropertyPercent*>(
        _source->addDynamicProperty("App::PropertyPercent", "Percent"));
    auto* precision = dynamic_cast<App::PropertyPrecision*>(
        _source->addDynamicProperty("App::PropertyPrecision", "Precision"));
    ASSERT_NE(percent, nullptr);
    ASSERT_NE(precision, nullptr);
    auto* limits = new App::PropertyPercent::Constraints(-10, 10, 1);
    limits->setDeletable(true);
    percent->setConstraints(limits);
    precision->setConstraints(nullptr);

    const auto integer = Gui::copyPropertyValueFromPythonRhs(*percent, "-5");
    const auto floating = Gui::copyPropertyValueFromPythonRhs(*precision, "-5.5");
    ASSERT_TRUE(integer);
    ASSERT_TRUE(floating);
    const auto identity = _document->collaborationObjectIdentity(*_source);
    const auto outcome = Gui::submitDocumentPropertyEdit(
        *_document, {{identity, "Percent", *integer}, {identity, "Precision", *floating}});
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return !Gui::documentExecutionLaneBusy(*_document);
    }, 5000));
    EXPECT_EQ(percent->getValue(), -5);
    EXPECT_DOUBLE_EQ(precision->getValue(), -5.5);
}

template<typename Property>
void editMixedLimits(App::Document& document, App::DocumentObject* source,
                     App::DocumentObject* target, const char* type, const QString& input)
{
    auto* limited = dynamic_cast<Property*>(source->addDynamicProperty(type, "Offset", "Test"));
    auto* unlimited = dynamic_cast<Property*>(target->addDynamicProperty(type, "Offset", "Test"));
    ASSERT_NE(limited, nullptr);
    ASSERT_NE(unlimited, nullptr);
    unlimited->setConstraints(nullptr);
    limited->setValue(2);
    unlimited->setValue(2);

    Gui::PropertyEditor::PropertyEditor editor;
    editor.buildUp({{"Offset", {limited, unlimited}}});
    const auto index = editor.model()->index(0, 1, editor.model()->index(0, 0));
    editor.openEditor(index);
    auto* spin = qobject_cast<QAbstractSpinBox*>(editor.indexWidget(index));
    ASSERT_NE(spin, nullptr);
    auto* field = spin->findChild<QLineEdit*>();
    ASSERT_NE(field, nullptr);
    if (auto* percent = qobject_cast<QSpinBox*>(spin)) {
        field->setText(input + percent->suffix());
        spin->interpretText();
    }
    else if (qobject_cast<QDoubleSpinBox*>(spin)) {
        field->setText(input);
        spin->interpretText();
    }
    else {
        field->setText(input);
        QTest::keyClick(spin, Qt::Key_Return);
    }
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return !Gui::documentExecutionLaneBusy(document);
    }, 5000));
    EXPECT_EQ(limited->getValue(), 0);
    EXPECT_EQ(unlimited->getValue(), -5);
}

TEST_F(CollaborationResponsivenessTest, propertyEditMixedLengthLimits)
{
    editMixedLimits<App::PropertyLength>(
        *_document, _source, _target, "App::PropertyLength", QStringLiteral("-5 mm"));
}

TEST_F(CollaborationResponsivenessTest, propertyEditMixedPercentLimits)
{
    editMixedLimits<App::PropertyPercent>(
        *_document, _source, _target, "App::PropertyPercent", QStringLiteral("-5"));
}

TEST_F(CollaborationResponsivenessTest, propertyEditMixedPrecisionLimits)
{
    editMixedLimits<App::PropertyPrecision>(
        *_document, _source, _target, "App::PropertyPrecision", QStringLiteral("-5"));
}

TEST_F(CollaborationResponsivenessTest, joinedRecomputeSharesProgressAndRespectsStatusBarPreference)
{
    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    auto* sequencer = window->findChild<QProgressBar*>(QStringLiteral("progressBar"));
    ASSERT_NE(sequencer, nullptr);
    const auto enabled = sequencer->property("userEnabled");
    const bool hidden = sequencer->isHidden();
    const auto restore = qScopeGuard([&] {
        sequencer->setVisible(!hidden);
        sequencer->setProperty("userEnabled", enabled);
    });
    sequencer->setProperty("userEnabled", true);
    auto* blocker = _document->addObject<App::FeatureTestAsyncBlocker>("SlowFeature");
    ASSERT_NE(blocker, nullptr);
    // Let the coordinator report a finished feature before pausing the owner.
    auto* input = dynamic_cast<App::PropertyLink*>(
        blocker->addDynamicProperty("App::PropertyLink", "Input"));
    ASSERT_NE(input, nullptr);
    input->setValue(_source);
    _source->touch();
    const auto release = blockRecomputeUntilReleased();
    blocker->touch();
    const auto first = Gui::submitDocumentRecompute(*_document);
    ASSERT_TRUE(first.accepted()) << first.diagnostic;
    ASSERT_TRUE(QTest::qWaitFor([] {
        return App::FeatureTestAsyncBlocker::waitUntilStarted(0ms);
    }, 5000));
    const auto joined = Gui::submitDocumentRecompute(*_document);
    ASSERT_TRUE(joined.accepted()) << joined.diagnostic;
    ASSERT_EQ(joined.commandId, first.commandId);

    const auto bars = [window] {
        return window->findChildren<QProgressBar*>(QStringLiteral("documentCommandProgress"));
    };
    App::DocumentCommandHandle command(first.commandId, _document->executionHandle().identity());
    ASSERT_TRUE(
        QTest::qWaitFor(
            [&] {
                const auto current = bars();
                if (current.size() != 1 || current.front()->maximum() != 100) {
                    return false;
                }
                const auto snapshot = command.status();
                const int progress = qRound(100.0 * snapshot.progress);
                return progress > 0 && current.front()->value() == progress;
            },
            5000
        )
    );
    // A later poll should restore the command's value on a reset indicator.
    auto* indicator = bars().front();
    indicator->reset();
    ASSERT_TRUE(
        QTest::qWaitFor(
            [&] {
                const auto current = bars();
                if (current.size() != 1 || current.front() != indicator) {
                    return false;
                }
                const auto snapshot = command.status();
                return indicator->value() == qRound(100.0 * snapshot.progress);
            },
            5000
        )
    );
    // A blocking operation takes over the status bar until its sequencer hides.
    sequencer->show();
    ASSERT_TRUE(QTest::qWaitFor([&] { return bars().isEmpty(); }, 5000));
    EXPECT_FALSE(command.status().terminal());
    sequencer->hide();
    ASSERT_TRUE(QTest::qWaitFor([&] { return bars().size() == 1; }, 5000));
    sequencer->setProperty("userEnabled", false);
    ASSERT_TRUE(QTest::qWaitFor([&] { return bars().isEmpty(); }, 5000));
    EXPECT_FALSE(command.status().terminal());
    sequencer->setProperty("userEnabled", true);
    ASSERT_TRUE(QTest::qWaitFor([&] { return bars().size() == 1; }, 5000));

    App::FeatureTestAsyncBlocker::releaseBlocker();
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return command.status().terminal() && bars().isEmpty();
    }, 5000));
    EXPECT_EQ(command.status().state, App::DocumentCommandState::Completed);
}

TEST_F(CollaborationResponsivenessTest, failedRecomputeClearsItsProgressIndicator)
{
    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    auto* blocker = _document->addObject<App::FeatureTestAsyncBlocker>("SlowFeature");
    auto* failure = _document->addObject<App::FeatureTestException>("Failure");
    ASSERT_NE(blocker, nullptr);
    ASSERT_NE(failure, nullptr);
    auto* input = dynamic_cast<App::PropertyLink*>(
        failure->addDynamicProperty("App::PropertyLink", "Input"));
    ASSERT_NE(input, nullptr);
    input->setValue(blocker);
    const auto release = blockRecomputeUntilReleased();
    blocker->touch();
    failure->touch();
    const auto outcome = Gui::submitDocumentRecompute(*_document);
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    App::DocumentCommandHandle command(outcome.commandId, _document->executionHandle().identity());
    const auto indicator = [window] {
        return window->findChild<QProgressBar*>(QStringLiteral("documentCommandProgress"));
    };
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return App::FeatureTestAsyncBlocker::waitUntilStarted(0ms) && indicator();
    }, 5000));
    App::FeatureTestAsyncBlocker::releaseBlocker();
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return command.status().terminal() && !indicator();
    }, 5000));
    EXPECT_EQ(command.status().state, App::DocumentCommandState::Failed);
    EXPECT_FALSE(command.status().diagnostic.empty());
}

TEST_F(CollaborationResponsivenessTest, progressBelongsOnlyToTheActiveDocument)
{
    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    const auto name = app.getUniqueDocumentName("otherProgressDocument");
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto* other = app.newDocument(name.c_str(), "Other", flags);
    ASSERT_NE(other, nullptr);
    const auto cleanup = qScopeGuard([&] {
        gui->setActiveDocument(_guiDocument);
        app.closeDocument(name.c_str());
    });
    auto* blocker = _document->addObject<App::FeatureTestAsyncBlocker>("SlowFeature");
    ASSERT_NE(blocker, nullptr);
    const auto indicator = [window] {
        return window->findChild<QProgressBar*>(QStringLiteral("documentCommandProgress"));
    };
    for (App::Document* active : {other, static_cast<App::Document*>(nullptr), _document}) {
        gui->setActiveDocument(active ? gui->getDocument(active) : nullptr);
        ASSERT_EQ(app.getActiveDocument(), active);
        const auto release = blockRecomputeUntilReleased();
        blocker->touch();
        const auto outcome = Gui::submitDocumentRecompute(*_document);
        ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
        ASSERT_TRUE(QTest::qWaitFor([] {
            return App::FeatureTestAsyncBlocker::waitUntilStarted(0ms);
        }, 5000));
        if (active == _document) {
            ASSERT_TRUE(QTest::qWaitFor([&] { return indicator() != nullptr; }, 5000));
        }
        else {
            // Keep the command running past the delay and at least one refresh.
            EXPECT_FALSE(QTest::qWaitFor([&] { return indicator() != nullptr; }, 250));
        }
        App::FeatureTestAsyncBlocker::releaseBlocker();
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return !Gui::documentExecutionLaneBusy(*_document) && !indicator();
        }, 5000));
    }
}

TEST_F(CollaborationResponsivenessTest, guiIngressRecomputesUntouchedFeatureOnlyWhenForced)
{
    auto* feature = dynamic_cast<App::FeatureTest*>(_source);
    ASSERT_NE(feature, nullptr);
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);

    // Check normal admission both before and after the forced execution.
    for (const bool force : {false, true, false}) {
        SCOPED_TRACE(force);
        ASSERT_FALSE(feature->isTouched());
        ASSERT_EQ(feature->mustRecompute(), 0);
        const auto executionsBefore = feature->ExecCount.getValue();
        Gui::DocumentRecomputeSubmitRequest request;
        request.featureIds = {feature->getNameInDocument()};
        request.force = force;
        const auto outcome = Gui::submitDocumentRecompute(*_document, request);
        ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
        App::DocumentCommandHandle handle(
            outcome.commandId, _document->executionHandle().identity());
        const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(30s);
        auto snapshot = handle.status();
        while ((!snapshot.terminal() || !lane->isIdle())
               && std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(1ms);
            snapshot = handle.status();
        }
        ASSERT_TRUE(snapshot.terminal()) << "GUI recompute did not finish before timeout";
        ASSERT_TRUE(lane->isIdle());
        ASSERT_EQ(snapshot.state, App::DocumentCommandState::Completed)
            << snapshot.diagnostic;
        EXPECT_EQ(feature->ExecCount.getValue(), executionsBefore + (force ? 1 : 0));
    }
}

TEST_F(CollaborationResponsivenessTest,
       detachedPreparationKeepsEventLoopAndCameraResponsiveWithoutStalingCommit)
{
    Gui::View3DInventor view(_guiDocument, nullptr);
    auto* viewer = view.getViewer();
    ASSERT_NE(viewer, nullptr);
    viewer->setAnimationEnabled(false);
    view.resize(240, 180);
    view.show();
    QApplication::processEvents();

    const auto initialOrientation = viewer->getCameraOrientation();
    auto targetOrientation = Gui::Camera::isometric();
    if (Gui::Camera::rotationsMatch(initialOrientation, targetOrientation)) {
        targetOrientation = Gui::Camera::front();
    }
    ASSERT_FALSE(Gui::Camera::rotationsMatch(initialOrientation, targetOrientation));

    GateScenario scenario;
    App::CollaborativeOperationIntent intent;
    intent.operationType = ResponsiveOperationType;
    intent.arguments = {{"scenario", scenario.token},
                        {"source", "Source"},
                        {"target", "Target"}};
    const auto executionId = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().prepareEditAsync(
            _session.sessionId(),
            "gui-responsive-preparation",
            intent,
            "phase-3-gui-responsiveness-acceptance");
    });
    const bool preparationStarted = scenario.gate->waitUntilEntered();
    EXPECT_TRUE(preparationStarted);

    const auto wildcardKey = App::DocumentRevisionKey::unknownModelMutation();
    const auto wildcardBeforeCamera =
        _document->collaborationRevisions().current(wildcardKey);
    const auto documentDirtyBeforeCamera = _document->isTouched();
    const auto guiDirtyBeforeCamera = _guiDocument->isModified();
    bool timerFired = false;
    QTimer::singleShot(0, [&timerFired] { timerFired = true; });
    viewer->setCameraOrientation(targetOrientation);
    QApplication::processEvents();

    const auto runningStatus =
        _document->collaborationService().preparedEditStatus(executionId);
    EXPECT_TRUE(timerFired);
    EXPECT_TRUE(Gui::Camera::rotationsMatch(viewer->getCameraOrientation(), targetOrientation));
    ASSERT_TRUE(runningStatus.has_value());
    EXPECT_EQ(runningStatus->status, App::PreparedEditExecutionStatus::Running);
    EXPECT_EQ(_document->collaborationRevisions().current(wildcardKey),
              wildcardBeforeCamera);
    EXPECT_EQ(_document->isTouched(), documentDirtyBeforeCamera);
    EXPECT_EQ(_guiDocument->isModified(), guiDirtyBeforeCamera);

    scenario.gate->release();
    ASSERT_TRUE(waitForTerminal(_document->collaborationService(), executionId).has_value());
    auto prepared = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().takePreparedEdit(
            _session.sessionId(), executionId);
    });
    ASSERT_TRUE(prepared.has_value());
    ASSERT_EQ(prepared->status, App::PreparedEditExecutionStatus::Completed);
    ASSERT_NE(prepared->preparedEdit, nullptr);

    const auto commit = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().commitEdit(
            _session.sessionId(), *prepared->preparedEdit);
    });
    EXPECT_TRUE(commit.committed());
    EXPECT_EQ(_target->Label.getStrValue(), "Source-before/detached");
    EXPECT_TRUE(Gui::Camera::rotationsMatch(viewer->getCameraOrientation(), targetOrientation));
}

TEST_F(CollaborationResponsivenessTest, admissionDefersLivePresentationUpdates)
{
    QApplication::processEvents();
    ASSERT_TRUE(App::MainThreadSignalConfig::isMainThread());
    ASSERT_FALSE(Gui::documentExecutionLaneBusy(*_document));
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    App::beginAtomicPresentationMutationTarget(*_document);
    EXPECT_TRUE(_guiDocument->deferLivePresentationUpdates());
    App::endAtomicPresentationMutationTarget(*_document);
    EXPECT_FALSE(_guiDocument->deferLivePresentationUpdates());
}

TEST_F(CollaborationResponsivenessTest, idleLiveCatchUpDoesNotProbePendingRecompute)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    auto* pending = new PendingRecomputeProbe;
    _document->addObject(pending, "PendingRecomputeProbe");
    pending->purgeTouched();
    ASSERT_FALSE(Gui::documentExecutionLaneBusy(*_document));
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    int refreshCalls = 0;
    provider->refresh = [&] { ++refreshCalls; };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });
    pending->probes = 0;

    // Idle dirty features can be presented without waiting for recompute.
    EXPECT_NO_THROW(_guiDocument->catchUpIdleLivePresentation());
    EXPECT_EQ(pending->probes, 0u);
    EXPECT_EQ(refreshCalls, 1);
}

TEST_F(CollaborationResponsivenessTest, queuedLiveCatchUpRunsOnRequestAndOnlyOnce)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    int refreshCalls = 0;
    const auto countNextRefresh = [&] {
        provider->refresh = [&] { ++refreshCalls; };
    };
    countNextRefresh();
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    EXPECT_TRUE(_guiDocument->applyQueuedLivePresentation());
    EXPECT_EQ(refreshCalls, 0) << "nothing was queued";

    _guiDocument->scheduleLivePresentationCatchUp();
    App::beginAtomicPresentationMutationTarget(*_document);
    EXPECT_FALSE(_guiDocument->applyQueuedLivePresentation());
    App::endAtomicPresentationMutationTarget(*_document);
    {
        // The same thread may nest refreshes; another thread's refresh refuses ours.
        std::promise<bool> acquired;
        std::promise<void> release;
        std::thread other([&] {
            App::LivePresentationRefreshScope refresh;
            acquired.set_value(refresh.acquired());
            release.get_future().wait();
        });
        EXPECT_TRUE(acquired.get_future().get());
        EXPECT_FALSE(_guiDocument->applyQueuedLivePresentation());
        release.set_value();
        other.join();
    }
    EXPECT_EQ(refreshCalls, 0) << "a refused catch-up must not touch the live scene";

    EXPECT_TRUE(_guiDocument->applyQueuedLivePresentation());
    EXPECT_EQ(refreshCalls, 1) << "the refused catch-up must stay queued";

    countNextRefresh();
    QApplication::processEvents();
    EXPECT_EQ(refreshCalls, 1) << "the event loop repeated a catch-up that was already applied";
}

TEST_F(CollaborationResponsivenessTest, unchangedCompatibilityReadDoesNotRefreshAllViewProviders)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    // Complete the setup's real presentation work before observing the read.
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    int refreshCalls = 0;
    provider->refresh = [&] { ++refreshCalls; };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    std::string captured;
    App::CollaborationCompatibilityMutationOptions options;
    options.recomputePolicy = App::CollaborationCompatibilityRecomputePolicy::Deferred;
    const auto result = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().commitCompatibilityMutationWithOptions(
            {App::CollaborationCompatibilityScope::UnknownModel, {}, {}, {}},
            [&] { captured = provider->getObject()->Label.getStrValue(); }, options);
    });
    ASSERT_TRUE(result.committed()) << result.message;
    QApplication::processEvents();
    EXPECT_EQ(captured, provider->getObject()->Label.getStrValue());
    EXPECT_EQ(refreshCalls, 0)
        << "an unchanged owner capture replayed every provider's App properties";
}

TEST_F(CollaborationResponsivenessTest, stableCommitKeepsDeferredPropertyRefresh)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    int refreshCalls = 0;
    std::string presented;
    provider->refresh = [&] {
        ++refreshCalls;
        presented = provider->getObject()->Label.getStrValue();
    };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    App::CollaborationCompatibilityMutationOptions options;
    options.recomputePolicy = App::CollaborationCompatibilityRecomputePolicy::Deferred;
    const auto result = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().commitCompatibilityMutationWithOptions(
            {App::CollaborationCompatibilityScope::UnknownModel, {}, {}, {}},
            [&] { provider->getObject()->Label.setValue("Deferred property presented"); }, options);
    });
    ASSERT_TRUE(result.committed()) << result.message;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (refreshCalls == 0 && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(refreshCalls, 1);
    EXPECT_EQ(presented, "Deferred property presented");
}

TEST_F(CollaborationResponsivenessTest, stableCommitKeepsDeferredVisibilityRefresh)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    const bool before = provider->getObject()->Visibility.getValue();
    ASSERT_EQ(provider->Visibility.getValue(), before);

    App::CollaborationCompatibilityMutationOptions options;
    options.recomputePolicy = App::CollaborationCompatibilityRecomputePolicy::Deferred;
    const auto result = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
        return _document->collaborationService().commitCompatibilityMutationWithOptions(
            {App::CollaborationCompatibilityScope::UnknownModel, {}, {}, {}},
            [&] { provider->getObject()->Visibility.setValue(!before); }, options);
    });
    ASSERT_TRUE(result.committed()) << result.message;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while ((provider->Visibility.getValue() == before
            || _guiDocument->hasDeferredVisibilityChange(provider))
           && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(provider->getObject()->Visibility.getValue(), !before);
    EXPECT_EQ(provider->Visibility.getValue(), !before);
    EXPECT_FALSE(_guiDocument->hasDeferredVisibilityChange(provider));
}

TEST_F(CollaborationResponsivenessTest, committedRootSwapNeverExposesAnEmptyScene)
{
    Gui::View3DInventor view(_guiDocument, nullptr);
    auto* viewer = view.getViewer();
    ASSERT_NE(viewer, nullptr);
    SoSearchAction search;
    search.setName("CommittedPresentationRoot");
    search.setSearchingAll(true);
    search.apply(viewer->getSoRenderManager()->getSceneGraph());
    ASSERT_NE(search.getPath(), nullptr);
    auto* parent = dynamic_cast<SoSeparator*>(search.getPath()->getTail());
    ASSERT_NE(parent, nullptr);
    Gui::SoRefPtr<SoSeparator> first(new SoSeparator);
    Gui::SoRefPtr<SoSeparator> second(new SoSeparator);
    viewer->installCommittedPresentationRoot(first.get(), true);
    ASSERT_EQ(parent->getNumChildren(), 1);

    // An immediate sensor sees intermediate changes that a final scene check misses.
    std::vector<int> sizes;
    SoNodeSensor sensor([](void* data, SoSensor* sender) {
        auto* node = static_cast<SoNodeSensor*>(sender)->getAttachedNode();
        static_cast<std::vector<int>*>(data)->push_back(
            static_cast<SoSeparator*>(node)->getNumChildren());
    }, &sizes);
    sensor.setPriority(0);
    sensor.attach(parent);
    viewer->installCommittedPresentationRoot(first.get(), true);
    EXPECT_TRUE(sizes.empty());
    viewer->installCommittedPresentationRoot(second.get(), true);
    EXPECT_EQ(sizes, std::vector<int> {1});
    EXPECT_EQ(parent->getChild(0), second.get());
    viewer->installCommittedPresentationRoot(nullptr, true);
    EXPECT_EQ(parent->getNumChildren(), 0);
}

TEST_F(CollaborationResponsivenessTest,
       unchangedReadHandsBusyCommittedRootBackWithoutProviderRefresh)
{
    const auto sequenceBeforeSeed = _guiDocument->presentationCache().committedSequence();
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    Gui::View3DInventor view(_guiDocument, nullptr);
    auto* viewer = view.getViewer();
    ASSERT_NE(viewer, nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    _guiDocument->publishPresentationRevisionFromModel();
    ASSERT_TRUE(Gui::Test::pumpPresentationApplyUntilCommitted(*_guiDocument, sequenceBeforeSeed));
    ASSERT_NE(_guiDocument->presentationCache().committedCoinRoot(), nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();

    SoSearchAction search;
    search.setName("ObjectGroupSwitch");
    search.setSearchingAll(true);
    search.apply(viewer->getSoRenderManager()->getSceneGraph());
    ASSERT_NE(search.getPath(), nullptr);
    auto* liveSwitch = dynamic_cast<SoSwitch*>(search.getPath()->getTail());
    ASSERT_NE(liveSwitch, nullptr);
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    const auto restoreActive = qScopeGuard([&] {
        Gui::Application::Instance->setActiveDocument(_guiDocument);
    });
    for (const bool active : {true, false}) {
        SCOPED_TRACE(active ? "active document" : "inactive document");
        Gui::Application::Instance->setActiveDocument(active ? _guiDocument : nullptr);
        QApplication::processEvents();
        PreparationGate gate;
        auto work = lane->postToOwner([&] {
            lane->beginRecoverySnapshotOwnerWork();
            const auto endWork = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
            return gate.enter({});
        });
        const auto release = qScopeGuard([&] {
            gate.release();
            work.wait();
        });
        ASSERT_TRUE(gate.waitUntilEntered());
        ASSERT_FALSE(lane->isIdle());
        _guiDocument->syncCommittedPresentationInViewers();
        ASSERT_EQ(liveSwitch->whichChild.getValue(), SO_SWITCH_NONE);
        ASSERT_FALSE(_guiDocument->prefersCommittedPresentation())
            << "this root was installed for lane activity, not a pending full refresh";

        int refreshCalls = 0;
        provider->refresh = [&] { ++refreshCalls; };
        const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });
        gate.release();
        ASSERT_EQ(work.wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(lane->isIdle());
        std::string captured;
        App::CollaborationCompatibilityMutationOptions options;
        options.recomputePolicy = App::CollaborationCompatibilityRecomputePolicy::Deferred;
        const auto result = Gui::Test::invokeOnOwnerWorkerWhilePumpingGui([&] {
            return _document->collaborationService().commitCompatibilityMutationWithOptions(
                {App::CollaborationCompatibilityScope::UnknownModel, {}, {}, {}},
                [&] { captured = provider->getObject()->Label.getStrValue(); }, options);
        });
        ASSERT_TRUE(result.committed()) << result.message;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (liveSwitch->whichChild.getValue() != SO_SWITCH_ALL
               && std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_EQ(captured, provider->getObject()->Label.getStrValue());
        EXPECT_EQ(liveSwitch->whichChild.getValue(), SO_SWITCH_ALL)
            << "the immutable committed sibling still blocks live picking";
        EXPECT_EQ(refreshCalls, 0)
            << "a root-only handoff must not replay every provider's App properties";
    }
}

TEST_F(CollaborationResponsivenessTest,
       epochAdvanceBeforeQueuedHandoffPreservesCurrentAndLaterWakes)
{
    const auto sequenceBeforeSeed = _guiDocument->presentationCache().committedSequence();
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    Gui::View3DInventor view(_guiDocument, nullptr);
    auto* viewer = view.getViewer();
    ASSERT_NE(viewer, nullptr);
    SoSearchAction search;
    search.setName("ObjectGroupSwitch");
    search.setSearchingAll(true);
    search.apply(viewer->getSoRenderManager()->getSceneGraph());
    ASSERT_NE(search.getPath(), nullptr);
    auto* liveSwitch = dynamic_cast<SoSwitch*>(search.getPath()->getTail());
    ASSERT_NE(liveSwitch, nullptr);
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);

    // The geometry does not change in this regression. Same-instance epoch
    // advancement deliberately retains the last committed presentation, so
    // seed it once rather than requiring redundant fallback publications.
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();
    _guiDocument->publishPresentationRevisionFromModel();
    ASSERT_TRUE(Gui::Test::pumpPresentationApplyUntilCommitted(*_guiDocument, sequenceBeforeSeed));
    auto* const committedRoot = _guiDocument->presentationCache().committedCoinRoot();
    const auto committedSequence = _guiDocument->presentationCache().committedSequence();
    ASSERT_NE(committedRoot, nullptr);
    _guiDocument->catchUpIdleLivePresentation();
    QApplication::processEvents();

    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_EQ(_guiDocument->presentationCache().committedCoinRoot(), committedRoot);
        ASSERT_EQ(_guiDocument->presentationCache().committedSequence(), committedSequence);

        PreparationGate gate;
        auto work = lane->postToOwner([&] {
            lane->beginRecoverySnapshotOwnerWork();
            const auto endWork = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
            return gate.enter({});
        });
        const auto release = qScopeGuard([&] {
            gate.release();
            work.wait();
        });
        ASSERT_TRUE(gate.waitUntilEntered());
        _guiDocument->syncCommittedPresentationInViewers();
        ASSERT_EQ(liveSwitch->whichChild.getValue(), SO_SWITCH_NONE);
        gate.release();
        ASSERT_EQ(work.wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(lane->isIdle());

        int refreshCalls = 0;
        provider->refresh = [&] { ++refreshCalls; };
        const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });
        // The public signal exercises the real Gui stable observer. Queue its
        // handoff before advancing the same live instance through App's public
        // administrative recovery API. Its owner dispatch services marshalled
        // native work, not Qt timers, so the old handoff stays undelivered.
        _document->signalBecameStable(*_document);
        if (cycle < 2) {
            const auto before = _document->collaborationIdentity();
            const auto timerRan = std::make_shared<std::atomic_bool>(false);
            QTimer::singleShot(0, qApp, [timerRan] { timerRan->store(true); });
            const App::RecoverySnapshotSaveOptions recoveryOptions;
            const auto advanced = App::GetApplication().advanceDocumentCollaborationEpoch(
                *_document, recoveryOptions, "queued GUI handoff epoch regression");
            ASSERT_FALSE(timerRan->load())
                << "epoch advancement delivered Qt timers before the stale-wake check";
            ASSERT_EQ(advanced.instanceId, before.instanceId);
            ASSERT_NE(advanced.lifecycleEpoch, before.lifecycleEpoch);
            ASSERT_EQ(advanced.state, App::DocumentLifecycleState::Live);
            if (cycle == 1) {
                // A new-epoch wake can supersede the undelivered old wake. The
                // old callback must not clear that newer queue's ownership.
                _document->signalBecameStable(*_document);
            }
        }
        // Cycle0 must release/requeue a stale wake; cycle1 protects a newer
        // wake; cycle2 proves neither leaves the flag stuck for a later read.
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (liveSwitch->whichChild.getValue() != SO_SWITCH_ALL
               && std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_EQ(liveSwitch->whichChild.getValue(), SO_SWITCH_ALL);
        EXPECT_EQ(refreshCalls, 0);
        EXPECT_EQ(_guiDocument->presentationCache().committedCoinRoot(), committedRoot);
        EXPECT_EQ(_guiDocument->presentationCache().committedSequence(), committedSequence);
    }
}

TEST_F(CollaborationResponsivenessTest, busyActivationPreservesGuiAndAppUntilAdmissionEnds)
{
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto otherName = app.getUniqueDocumentName("deferredActivation");
    auto* other = app.newDocument(otherName.c_str(), "Deferred activation", flags);
    ASSERT_NE(other, nullptr);
    const auto closeOther = qScopeGuard([&] { app.closeDocument(otherName.c_str()); });
    auto* otherGui = gui->getDocument(other);
    ASSERT_NE(otherGui, nullptr);
    gui->setActiveDocument(_guiDocument);
    ASSERT_EQ(app.getActiveDocument(), _document);

    std::atomic_bool refreshing {false};
    OwnerAdmissionAttempt admission(*_document, refreshing);
    ASSERT_TRUE(admission.startAndWait());
    ASSERT_TRUE(admission.accepted);
    ASSERT_NO_THROW(gui->setActiveDocument(otherGui));
    int heartbeats = 0;
    QTimer heartbeat;
    heartbeat.setInterval(1);
    QObject::connect(&heartbeat, &QTimer::timeout, [&] { ++heartbeats; });
    heartbeat.start();
    const auto busyUntil = std::chrono::steady_clock::now() + 80ms;
    while (std::chrono::steady_clock::now() < busyUntil) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_GT(heartbeats, 0);
    EXPECT_EQ(gui->activeDocument(), _guiDocument);
    EXPECT_EQ(app.getActiveDocument(), _document);
    EXPECT_TRUE(_guiDocument->isActive());
    EXPECT_FALSE(otherGui->isActive());
    // The process lifecycle guard is unchanged; a direct App mutation is still
    // rejected while the GUI request waits without changing either side.
    EXPECT_THROW(app.setActiveDocument(other), Base::RuntimeError);

    admission.releaseAndJoin();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (gui->activeDocument() != otherGui && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(gui->activeDocument(), otherGui);
    EXPECT_EQ(app.getActiveDocument(), other);
    EXPECT_FALSE(_guiDocument->isActive());
    EXPECT_TRUE(otherGui->isActive());
}

TEST_F(CollaborationResponsivenessTest, latestDeferredActivationIncludesNullAndCurrentTarget)
{
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto firstName = app.getUniqueDocumentName("deferredFirst");
    const auto secondName = app.getUniqueDocumentName("deferredSecond");
    auto* first = app.newDocument(firstName.c_str(), "First", flags);
    auto* second = app.newDocument(secondName.c_str(), "Second", flags);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const auto closeOthers = qScopeGuard([&] {
        app.closeDocument(secondName.c_str());
        app.closeDocument(firstName.c_str());
    });
    auto* firstGui = gui->getDocument(first);
    auto* secondGui = gui->getDocument(second);
    ASSERT_NE(firstGui, nullptr);
    ASSERT_NE(secondGui, nullptr);
    std::atomic_bool refreshing {false};
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(cycle);
        gui->setActiveDocument(_guiDocument);
        OwnerAdmissionAttempt admission(*_document, refreshing);
        ASSERT_TRUE(admission.startAndWait());
        ASSERT_TRUE(admission.accepted);
        gui->setActiveDocument(firstGui);
        gui->setActiveDocument(secondGui);
        auto* expected = cycle == 0 ? secondGui : cycle == 1 ? nullptr : _guiDocument;
        if (cycle != 0) {
            gui->setActiveDocument(expected);
        }
        EXPECT_EQ(gui->activeDocument(), _guiDocument);
        EXPECT_EQ(app.getActiveDocument(), _document);
        admission.releaseAndJoin();
        // Service several retry periods even for a cancelled request, so an
        // obsolete first/second request cannot pass by publishing later.
        const auto deadline = std::chrono::steady_clock::now() + 100ms;
        while (std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_EQ(gui->activeDocument(), expected);
        EXPECT_EQ(app.getActiveDocument(), expected ? expected->getDocument() : nullptr);
    }
}

TEST_F(CollaborationResponsivenessTest, deferredActivationRejectsClosedAndAdvancedTargets)
{
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    std::atomic_bool refreshing {false};
    for (const bool closeTarget : {false, true}) {
        SCOPED_TRACE(closeTarget ? "closed/reopened target" : "advanced epoch");
        const auto otherName = app.getUniqueDocumentName("retiredActivation");
        auto* other = app.newDocument(otherName.c_str(), "Retired activation", flags);
        ASSERT_NE(other, nullptr);
        const auto closeOther = qScopeGuard([&] { app.closeDocument(otherName.c_str()); });
        auto* otherGui = gui->getDocument(other);
        ASSERT_NE(otherGui, nullptr);
        gui->setActiveDocument(_guiDocument);
        const auto before = other->collaborationIdentity();
        OwnerAdmissionAttempt admission(*_document, refreshing);
        ASSERT_TRUE(admission.startAndWait());
        ASSERT_TRUE(admission.accepted);
        gui->setActiveDocument(otherGui);
        admission.releaseAndJoin();
        const auto timerRan = std::make_shared<bool>(false);
        QTimer::singleShot(0, qApp, [timerRan] { *timerRan = true; });
        if (closeTarget) {
            ASSERT_TRUE(app.closeDocument(otherName.c_str()));
            other = app.newDocument(otherName.c_str(), "Replacement", flags);
            ASSERT_NE(other, nullptr);
            EXPECT_NE(other->collaborationIdentity().instanceId, before.instanceId);
        }
        else {
            const App::RecoverySnapshotSaveOptions options;
            const auto advanced = app.advanceDocumentCollaborationEpoch(
                *other, options, "deferred activation epoch regression");
            ASSERT_NE(advanced.lifecycleEpoch, before.lifecycleEpoch);
        }
        ASSERT_FALSE(*timerRan) << "setup serviced the deferred activation before retirement";
        const auto deadline = std::chrono::steady_clock::now() + 100ms;
        while (std::chrono::steady_clock::now() < deadline) {
            QApplication::processEvents();
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_EQ(gui->activeDocument(), _guiDocument)
            << "a stale tab request activated a retired or replacement target";
        gui->setActiveDocument(_guiDocument);
    }
}

TEST_F(CollaborationResponsivenessTest, activationReservationExcludesNewOwnerAdmission)
{
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto otherName = app.getUniqueDocumentName("reservedActivation");
    auto* other = app.newDocument(otherName.c_str(), "Reserved activation", flags);
    ASSERT_NE(other, nullptr);
    const auto closeOther = qScopeGuard([&] { app.closeDocument(otherName.c_str()); });
    auto* otherGui = gui->getDocument(other);
    ASSERT_NE(otherGui, nullptr);
    gui->setActiveDocument(_guiDocument);
    std::atomic_bool activating {true};
    OwnerAdmissionAttempt admission(*_document, activating);
    bool attempted = false;
    auto connection = app.signalActiveDocument.connect([&](const App::Document& document) {
        if (&document == other) {
            attempted = admission.startAndWait();
        }
    });
    const auto disconnect = qScopeGuard([&] { connection.disconnect(); });
    gui->setActiveDocument(otherGui);
    EXPECT_TRUE(attempted);
    EXPECT_FALSE(admission.accepted);
    EXPECT_FALSE(admission.rejection.empty());
    EXPECT_EQ(gui->activeDocument(), otherGui);
    EXPECT_EQ(app.getActiveDocument(), other);
    admission.releaseAndJoin();
}

TEST_F(CollaborationResponsivenessTest, explicitAppActivationSupersedesDeferredGuiActivation)
{
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto otherName = app.getUniqueDocumentName("supersededActivation");
    auto* other = app.newDocument(otherName.c_str(), "Superseded activation", flags);
    ASSERT_NE(other, nullptr);
    const auto closeOther = qScopeGuard([&] { app.closeDocument(otherName.c_str()); });
    auto* otherGui = gui->getDocument(other);
    ASSERT_NE(otherGui, nullptr);
    gui->setActiveDocument(_guiDocument);
    std::atomic_bool refreshing {false};
    OwnerAdmissionAttempt admission(*_document, refreshing);
    ASSERT_TRUE(admission.startAndWait());
    ASSERT_TRUE(admission.accepted);
    gui->setActiveDocument(otherGui);
    admission.releaseAndJoin();
    // Explicit App activation emits the current document even when unchanged.
    app.setActiveDocument(_document);
    const auto deadline = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(gui->activeDocument(), _guiDocument);
    EXPECT_EQ(app.getActiveDocument(), _document);
}

TEST_F(CollaborationResponsivenessTest, closingActiveDocumentRetiresHandlesWhenActivationIsDeferred)
{
    class PassiveView final: public Gui::BaseView
    {
    public:
        bool onMsg(const char*) override { return false; }
        bool onHasMsg(const char*) const override { return false; }
    } view;
    auto& app = App::GetApplication();
    auto* gui = Gui::Application::Instance;
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto otherName = app.getUniqueDocumentName("closingDeferredActivation");
    auto* other = app.newDocument(otherName.c_str(), "Closing activation", flags);
    ASSERT_NE(other, nullptr);
    const auto closeOther = qScopeGuard([&] { app.closeDocument(otherName.c_str()); });
    auto* otherGui = gui->getDocument(other);
    ASSERT_NE(otherGui, nullptr);
    gui->setActiveDocument(otherGui);
    // BaseView registration alone does not initialize its document. Production
    // passive widgets bind their initial document explicitly too; do not rely
    // on newDocument having emitted a second activation for the fixture.
    view.setDocument(otherGui);
    ASSERT_EQ(view.getGuiDocument(), otherGui);
    {
        // Pending recovery has no atomic mutation target, so irrevocable App
        // close is legal while live GUI activation must defer its reservation.
        App::RecoveryAdmission pendingRecovery;
        App::LivePresentationRefreshScope refresh;
        ASSERT_FALSE(refresh.acquired());
        ASSERT_TRUE(app.closeDocument(otherName.c_str()));
        EXPECT_EQ(gui->activeDocument(), nullptr);
        EXPECT_EQ(app.getActiveDocument(), nullptr);
        EXPECT_EQ(view.getGuiDocument(), nullptr);
        Base::PyGILStateLocker lock;
        EXPECT_TRUE(Py::Module("FreeCADGui").getAttr(std::string("ActiveDocument")).isNone());
    }
    QApplication::processEvents();
    EXPECT_EQ(gui->activeDocument(), nullptr);
    gui->setActiveDocument(_guiDocument);
}

TEST_F(CollaborationResponsivenessTest, idleActionsRetainRecomputeAndXLinkChecks)
{
    Gui::Application::Instance->setActiveDocument(_guiDocument);
    ASSERT_EQ(Gui::Application::Instance->activeDocument(), _guiDocument);
    auto* command = Gui::Application::Instance->commandManager().getCommandByName("Std_Refresh");
    auto* importCommand =
        Gui::Application::Instance->commandManager().getCommandByName("Std_LinkImportAll");
    ASSERT_NE(command, nullptr);
    ASSERT_NE(importCommand, nullptr);
    EXPECT_FALSE(command->isActive());
    EXPECT_FALSE(importCommand->isActive());

    auto* pending = new PendingRecomputeProbe;
    _document->addObject(pending, "PendingRecomputeProbe");
    pending->purgeTouched();
    pending->probes = 0;
    EXPECT_TRUE(command->isActive());
    EXPECT_FALSE(importCommand->isActive());
    EXPECT_GT(pending->probes, 0u);
}

TEST_F(CollaborationResponsivenessTest,
       livePresentationRefreshKeepsNewOwnerAdmissionOutUntilRefreshEnds)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    std::atomic_bool refreshing {false};
    OwnerAdmissionAttempt attempt(*_document, refreshing);
    bool attemptReturned = false;
    bool appWriteRejected = false;
    int refreshCalls = 0;
    provider->refresh = [&] {
        ++refreshCalls;
        refreshing.store(true, std::memory_order_release);
        const auto release = qScopeGuard([&] {
            refreshing.store(false, std::memory_order_release);
            attempt.release();
        });
        // updateData is reached strictly after catch-up's idle/deferral
        // checks. Admit the owner here to reproduce the former check/use gap.
        attemptReturned = attempt.startAndWait();
        try {
            provider->getObject()->Label.setValue("Refreshed after admission check");
        }
        catch (const Base::RuntimeError&) {
            appWriteRejected = true;
        }
    };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    EXPECT_NO_THROW(_guiDocument->catchUpIdleLivePresentation());
    attempt.releaseAndJoin();
    ASSERT_TRUE(attemptReturned) << "owner admission did not return before the watchdog";
    ASSERT_EQ(attempt.failure, nullptr);
    EXPECT_EQ(refreshCalls, 1);
    EXPECT_FALSE(attempt.acceptedDuringRefresh)
        << "owner admission started after the deferral check but before refresh finished";
    EXPECT_FALSE(appWriteRejected)
        << "a live presentation App write escaped to a foreign atomic admission";
    EXPECT_EQ(provider->getObject()->Label.getStrValue(),
              "Refreshed after admission check");

    // Refusing the overlapping admission is temporary: the legitimate owner
    // can rejoin once the GUI refresh has returned.
    EXPECT_NO_THROW(Gui::Test::runOnDocumentOwnerWhilePumpingGui(*_document, [&] {
        Gui::Test::beginAtomicPresentationMutationTargetWithRetry(*_document);
        const auto endAdmission = qScopeGuard([&] {
            App::endAtomicPresentationMutationTarget(*_document);
        });
        App::enforceAtomicPresentationMutationTarget(*_document);
    }));
}

TEST_F(CollaborationResponsivenessTest, committedTreeKeepsRowVisibilityIndependentOfScene)
{
    Gui::TreeWidget tree("tree-visibility");
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto name = App::GetApplication().getUniqueDocumentName("treeVisibility");
    auto* document = App::GetApplication().newDocument(name.c_str(), "tree visibility", flags);
    const auto close = qScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto* previous = document->addObject("App::Placement", "Previous");
    auto* current = document->addObject("App::Placement", "Current");
    ASSERT_NE(previous, nullptr);
    ASSERT_NE(current, nullptr);
    previous->Visibility.setValue(false);
    auto* provider = dynamic_cast<Gui::ViewProviderDocumentObject*>(gui->getViewProvider(current));
    ASSERT_NE(provider, nullptr);
    provider->ShowInTree.setValue(false);
    ASSERT_TRUE(current->Visibility.getValue());
    Gui::Test::recomputeWithoutBlockingGui(*document, "tree-visibility-setup");
    Gui::TreeWidget::updateStatus(false);
    QApplication::processEvents();
    Gui::installDocumentPresentationBoundaryHook();
    const auto before = gui->presentationCache().committedSequence();
    Gui::Test::runOnDocumentOwnerWhilePumpingGui(*document, [&] {
        App::invokeDocumentPresentationBoundary(*document);
    });
    QApplication::sendPostedEvents(QCoreApplication::instance(), QEvent::MetaCall);
    ASSERT_TRUE(Gui::Test::pumpPresentationApplyUntilCommitted(*gui, before));
    const auto rows = [&](App::DocumentObject* obj) {
        return tree.findItems(QString::fromUtf8(obj->Label.getValue()),
                              Qt::MatchExactly | Qt::MatchRecursive);
    };
    const auto previousRows = rows(previous);
    const auto currentRows = rows(current);
    ASSERT_EQ(previousRows.size(), 1);
    ASSERT_EQ(currentRows.size(), 1);
    ASSERT_FALSE(previousRows.front()->isHidden());
    ASSERT_TRUE(currentRows.front()->isHidden());

    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    PreparationGate gate;
    auto work = lane->postToOwner([&] {
        lane->beginRecoverySnapshotOwnerWork();
        const auto endWork = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
        return gate.enter({});
    });
    const auto release = qScopeGuard([&] {
        gate.release();
        work.wait();
    });
    ASSERT_TRUE(gate.waitUntilEntered());
    ASSERT_TRUE(Gui::shouldReadCommittedPresentation(*document));
    const auto label = Gui::committedPresentationPropertyDisplayValue(
        *document, *previous, "Label");
    ASSERT_TRUE(label);
    EXPECT_EQ(*label, previous->Label.getValue());
    ASSERT_TRUE(Gui::Selection().addSelection(name.c_str(), "Previous"));
    Gui::Selection().clearSelection();

    auto next = gui->presentationCache().current();
    ASSERT_TRUE(next);
    ++next->revision.sequence;
    const auto identity = document->collaborationObjectIdentity(*previous);
    for (auto& node : next->tree) {
        if (node.stableObjectIdentity == identity) {
            node.label = "Committed label";
        }
    }
    ASSERT_EQ(gui->presentationCache().tryCommit(std::move(*next)),
              Gui::PresentationCommitResult::Accepted);
    Gui::TreeWidget::updateStatus(false);
    EXPECT_EQ(previousRows.front()->text(0), QStringLiteral("Committed label"));
    EXPECT_FALSE(previousRows.front()->isHidden());
    EXPECT_TRUE(currentRows.front()->isHidden());
}

TEST_F(CollaborationResponsivenessTest,
       treeStatusRefreshKeepsNewOwnerAdmissionOutUntilRefreshEnds)
{
    Gui::TreeWidget tree("tree-status-admission-probe");
    App::DocumentInitFlags flags;
    flags.createView = false;
    const auto name = App::GetApplication().getUniqueDocumentName("treeRefresh");
    auto* document = App::GetApplication().newDocument(name.c_str(), "tree refresh", flags);
    const auto close = qScopeGuard([&] { App::GetApplication().closeDocument(name.c_str()); });
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto* object = document->addObject("App::DocumentObject", "RefreshProbe");
    auto ownedProvider = std::make_unique<LivePresentationProbe>();
    ownedProvider->attach(object);
    gui->addViewProvider(ownedProvider.get());
    auto* provider = ownedProvider.release();
    gui->signalNewObject(*provider);
    Gui::Test::recomputeWithoutBlockingGui(*document, "tree-refresh-setup");
    Gui::TreeWidget::updateStatus(false);
    QApplication::processEvents();

    std::atomic_bool refreshing {true};
    OwnerAdmissionAttempt attempt(*document, refreshing);
    bool attemptReturned = false;
    bool appWriteRejected = false;
    int probeCalls = 0;
    const auto connection = QObject::connect(
        &tree, &QTreeWidget::itemChanged,
        [&](QTreeWidgetItem* item, int) {
            if (probeCalls || item->text(0) != QStringLiteral("RefreshProbe")) {
                return;
            }
            ++probeCalls;
            const auto release = qScopeGuard([&] { attempt.release(); });
            // Icon/status changes run after the tree's idle checks. Admission
            // here recreates the live source-close/delete check/use race.
            attemptReturned = attempt.startAndWait();
            try {
                provider->getObject()->Label.setValue("Tree-refreshed");
            }
            catch (const Base::RuntimeError&) {
                appWriteRejected = true;
            }
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    provider->getObject()->touch();
    EXPECT_NO_THROW(QMetaObject::invokeMethod(&tree, "onUpdateStatus", Qt::DirectConnection));
    attempt.releaseAndJoin();
    ASSERT_EQ(probeCalls, 1);
    ASSERT_TRUE(attemptReturned);
    ASSERT_EQ(attempt.failure, nullptr);
    EXPECT_FALSE(attempt.acceptedDuringRefresh);
    EXPECT_FALSE(appWriteRejected);
    EXPECT_EQ(provider->getObject()->Label.getStrValue(), "Tree-refreshed");
}

TEST_F(CollaborationResponsivenessTest,
       changedObjectRefreshKeepsNewOwnerAdmissionOutUntilRefreshEnds)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    ASSERT_FALSE(_guiDocument->deferLivePresentationUpdates());

    std::atomic_bool refreshing {false};
    OwnerAdmissionAttempt attempt(*_document, refreshing);
    bool attemptReturned = false;
    bool appWriteRejected = false;
    int refreshCalls = 0;
    provider->refresh = [&] {
        ++refreshCalls;
        refreshing.store(true, std::memory_order_release);
        const auto release = qScopeGuard([&] {
            refreshing.store(false, std::memory_order_release);
            attempt.release();
        });
        attemptReturned = attempt.startAndWait();
        try {
            provider->getObject()->Label.setValue("Refreshed after changed-object check");
        }
        catch (const Base::RuntimeError&) {
            appWriteRejected = true;
        }
    };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    // Exercise the existing signal connection to slotChangedObject directly;
    // no pending App mutation or idle catch-up can supply the reservation.
    EXPECT_NO_THROW(_document->signalChangedObject(*provider->getObject(),
                                                  provider->getObject()->Label));
    attempt.releaseAndJoin();
    ASSERT_TRUE(attemptReturned) << "owner admission did not return before the watchdog";
    ASSERT_EQ(attempt.failure, nullptr);
    EXPECT_EQ(refreshCalls, 1);
    EXPECT_FALSE(attempt.acceptedDuringRefresh);
    EXPECT_FALSE(appWriteRejected);
    EXPECT_EQ(provider->getObject()->Label.getStrValue(),
              "Refreshed after changed-object check");

    EXPECT_NO_THROW(Gui::Test::runOnDocumentOwnerWhilePumpingGui(*_document, [&] {
        Gui::Test::beginAtomicPresentationMutationTargetWithRetry(*_document);
        const auto endAdmission = qScopeGuard([&] {
            App::endAtomicPresentationMutationTarget(*_document);
        });
        App::enforceAtomicPresentationMutationTarget(*_document);
    }));
}

TEST_F(CollaborationResponsivenessTest,
       deferredLivePresentationRefreshResumesAfterOwnerAdmissionEnds)
{
    auto* provider = addLivePresentationProbe();
    ASSERT_NE(provider, nullptr);
    std::atomic_bool refreshing {false};
    OwnerAdmissionAttempt attempt(*_document, refreshing);
    int refreshCalls = 0;
    provider->refresh = [&] {
        ++refreshCalls;
        provider->getObject()->Label.setValue("Refreshed after owner release");
    };
    const auto clearProbe = qScopeGuard([&] { provider->refresh = {}; });

    const bool attemptReturned = attempt.startAndWait();
    if (attemptReturned && !attempt.failure) {
        EXPECT_TRUE(attempt.accepted);
        EXPECT_NO_THROW(_guiDocument->catchUpIdleLivePresentation());
        EXPECT_EQ(refreshCalls, 0);
    }
    attempt.releaseAndJoin();
    ASSERT_TRUE(attemptReturned) << "owner admission did not return before the watchdog";
    ASSERT_EQ(attempt.failure, nullptr);
    ASSERT_TRUE(attempt.accepted);

    EXPECT_NO_THROW(_guiDocument->catchUpIdleLivePresentation());
    QApplication::processEvents();
    EXPECT_EQ(refreshCalls, 1);
    EXPECT_EQ(provider->getObject()->Label.getStrValue(), "Refreshed after owner release");
    EXPECT_FALSE(App::atomicPresentationMutationAdmissionActive());
}

TEST_F(CollaborationResponsivenessTest,
       presentationCallbackWaitsForIdleLaneEvenWhenModelIsReady)
{
    QApplication::processEvents();
    auto* lane = _document->executionLane();
    ASSERT_NE(lane, nullptr);
    PreparationGate gate;
    auto work = lane->postToOwner([&] {
        lane->beginRecoverySnapshotOwnerWork();
        const auto endWork = qScopeGuard([&] { lane->endRecoverySnapshotOwnerWork(); });
        return gate.enter({});
    });
    const auto release = qScopeGuard([&] {
        gate.release();
        work.wait();
    });
    ASSERT_TRUE(gate.waitUntilEntered());
    ASSERT_TRUE(_document->getMutationReadiness().ready);
    ASSERT_FALSE(lane->isIdle());
    ASSERT_TRUE(_guiDocument->deferLivePresentationUpdates());

    Base::PyGILStateLocker gil;
    PyObject* globals = PyDict_New();
    ASSERT_NE(globals, nullptr);
    const auto releaseGlobals = qScopeGuard([&] { Py_DECREF(globals); });
    ASSERT_EQ(PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins()), 0);
    PyObject* calls = PyList_New(0);
    ASSERT_NE(calls, nullptr);
    const auto releaseCalls = qScopeGuard([&] { Py_DECREF(calls); });
    ASSERT_EQ(PyDict_SetItemString(globals, "calls", calls), 0);
    PyObject* callback = PyRun_String("lambda: calls.append(1)", Py_eval_input, globals, globals);
    ASSERT_NE(callback, nullptr);
    const auto releaseCallback = qScopeGuard([&] { Py_DECREF(callback); });
    PyObject* document = _document->getPyObject();
    const auto releaseDocument = qScopeGuard([&] { Py_DECREF(document); });

    auto invoke = [&](bool targeted) {
        PyObject* args = targeted ? PyTuple_Pack(2, callback, document)
                                  : PyTuple_Pack(1, callback);
        PyObject* result = Gui::ApplicationPy::sTryRunPresentationCallback(nullptr, args);
        Py_DECREF(args);
        if (!result) {
            PyErr_Print();
            return -1;
        }
        const int truth = PyObject_IsTrue(result);
        Py_DECREF(result);
        return truth;
    };

    // Snapshot owner work holds no mutation admission, so the old global-only
    // reservation admits it. The target lane must still reject presentation.
    EXPECT_EQ(invoke(false), 1);
    EXPECT_EQ(PyList_Size(calls), 1);
    EXPECT_EQ(invoke(true), 0);
    EXPECT_EQ(PyList_Size(calls), 1);

    gate.release();
    ASSERT_EQ(work.wait_for(5s), std::future_status::ready);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!lane->isIdle() && std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::yield();
    }
    ASSERT_TRUE(lane->isIdle());
    EXPECT_EQ(invoke(true), 1);
    EXPECT_EQ(PyList_Size(calls), 2);
}

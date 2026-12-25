// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QScopeGuard>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <new>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <string>

#include "Base/Quantity.h"
#include "Base/Interpreter.h"
#include "Base/Tools.h"

#include "App/Application.h"
#include "App/Document.h"
#include "App/DocumentCollaborationService.h"
#include "App/DocumentObject.h"
#include "App/DocumentObjectGroup.h"
#include "App/Expression.h"
#include "App/ExpressionParser.h"
#include "App/FeatureTest.h"
#include "App/GenericIsolatedRecompute.h"
#include "App/RecomputeHandle.h"
#include "App/ObjectIdentifier.h"
#include "App/PropertyExpressionEngine.h"
#include "App/PropertyLinks.h"
#include "App/private/RecomputeBacklinkTarget.h"
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
#include "App/private/MainThreadSignalTestHooks.h"
#endif
#include "App/Transactions.h"

#include "src/App/InitApplication.h"
#include "src/TimeScale.h"

// clang-format off

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace App
{
AppExport void registerExpressionContainerUndoConnectTestHook(void (*hook)()) noexcept;
AppExport void markExpressionContainerSnapshotForTest(PropertyExpressionContainer& container);
AppExport void registerExpressionContainerWithdrawWaitHook(void (*hook)()) noexcept;
}  // namespace App
#endif

namespace App::Internal
{
void setPostMarkClosingHookForTesting(void (*hook)());
}

namespace
{
struct CopyTracker
{
    int copiesCreated = 0;
    int copiesDestroyed = 0;
    int relabelsOnOriginals = 0;
    int relabelsOnCopies = 0;
    bool throwOnCopy = false;
    int throwAtCopyNumber = 0;
};

class CopyTrackingExpression final: public App::NumberExpression
{
public:
    CopyTrackingExpression(const App::DocumentObject* owner,
                           double value,
                           std::shared_ptr<CopyTracker> tracker,
                           bool isCopy = false)
        : App::NumberExpression(owner, Base::Quantity(value))
        , tracker(std::move(tracker))
        , isCopy(isCopy)
    {
        if (this->isCopy) {
            ++this->tracker->copiesCreated;
        }
    }

    ~CopyTrackingExpression() override
    {
        if (isCopy) {
            ++tracker->copiesDestroyed;
        }
    }

protected:
    App::Expression* _copy() const override
    {
        if (tracker->throwOnCopy && tracker->copiesCreated + 1 >= tracker->throwAtCopyNumber) {
            throw Base::RuntimeError("Injected expression copy failure");
        }
        return new CopyTrackingExpression(getOwner(), getValue(), tracker, true);
    }

    bool _relabeledDocument(const std::string& oldName,
                            const std::string& newName,
                            App::ExpressionVisitor& visitor) override
    {
        if (isCopy) {
            ++tracker->relabelsOnCopies;
        }
        else {
            ++tracker->relabelsOnOriginals;
        }
        return App::NumberExpression::_relabeledDocument(oldName, newName, visitor);
    }

private:
    std::shared_ptr<CopyTracker> tracker;
    bool isCopy = false;
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
class ProbeExpressionContainer final: public App::PropertyExpressionContainer
{
public:
    unsigned int getMemSize() const override
    {
        return 0;
    }

    App::Property* Copy() const override
    {
        return nullptr;
    }

    void Paste(const App::Property&) override {}

    void getLinksTo(std::vector<App::ObjectIdentifier>&,
                    App::DocumentObject*,
                    const char*,
                    bool) const override
    {}

    bool adjustLink(const std::set<App::DocumentObject*>&) override
    {
        return false;
    }

    App::Property* CopyOnLinkReplace(const App::DocumentObject*,
                                     App::DocumentObject*,
                                     App::DocumentObject*) const override
    {
        return nullptr;
    }

    std::map<App::ObjectIdentifier, const App::Expression*> getExpressions() const override
    {
        return {};
    }

    void setExpressions(std::map<App::ObjectIdentifier, App::ExpressionPtr>&&) override {}

protected:
    void onRelabeledDocument(const App::Document&) override {}
    void onRenameDynamicProperty(const App::Property&, const char*) override {}
    void onMoveDynamicProperty(const App::Property&, const App::DocumentObject&) override {}
};
#endif

App::DocumentRecomputeId nextRecomputeId(App::Document& document)
{
    App::DocumentRecomputeId id = 1;
    while (document.recomputeCoordinator().status(id)) { ++id; }
    return id;
}

bool executedFailureSince(App::Document& document, App::DocumentRecomputeId id,
                          const std::string& name)
{
    while (const auto snapshot = document.recomputeCoordinator().status(id++)) {
        for (const auto& feature : snapshot->features) {
            if (feature.featureId == name && feature.executed
                && feature.state == App::DocumentRecomputeFeatureState::Failed) {
                return true;
            }
        }
    }
    return false;
}
}

class PropertyExpressionEngineTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _doc_name = App::GetApplication().getUniqueDocumentName("test");
        _this_doc = App::GetApplication().newDocument(_doc_name.c_str(), "testUser");
        _this_obj = _this_doc -> addObject("Sketcher::SketchObject");
        _source_name = std::string("this_origin");
        _source_prop = _this_obj -> addDynamicProperty("App::PropertyString", _source_name.c_str()); // property with length as string
        _target_name = std::string("this_length");
        _target_prop = _this_obj -> addDynamicProperty("App::PropertyLength", _target_name.c_str()); // property with reference to source
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_doc_name.c_str());
    }

    std::string doc_name() { return _doc_name; }
    App::Document* this_doc() { return _this_doc; }
    App::DocumentObject* this_obj() { return _this_obj; }
    std::string source_name() { return _source_name; }
    App::Property* source_prop() { return _source_prop; }
    std::string target_name() { return _target_name; }
    App::Property* target_prop() { return _target_prop; }

private:
    std::string _doc_name;
    App::Document* _this_doc {};
    App::DocumentObject* _this_obj {};
    std::string _source_name;
    App::Property* _source_prop {};
    std::string _target_name;
    App::Property* _target_prop {};
};

// https://github.com/FreeCAD/FreeCAD/issues/11965
TEST_F(PropertyExpressionEngineTest, executeCrossPropertyReference)
{
    auto source_text = std::string("1.5 m"); // provided in source
    auto target_text = std::string("1500 mm"); // expected in target

    auto source_path = App::ObjectIdentifier::parse(this_obj(), source_name());
    source_prop()->setPathValue(source_path, source_text);

    auto target_expr = "parsequant(" + source_name() + ")"; // Solution B: parsequant() function

    auto target_path = App::ObjectIdentifier::parse(this_obj(), target_name());
    std::shared_ptr<App::Expression> target_rule(App::Expression::parse(this_obj(), target_expr));
    this_obj()->setExpression(target_path, target_rule);

    this_obj() -> ExpressionEngine.execute();

    auto source_entry = source_prop() -> getPathValue(source_path);
    ASSERT_TRUE(source_entry.type() == typeid(std::string));
    auto source_value = App::any_cast<std::string>(source_entry);

    auto target_entry = target_prop() -> getPathValue(target_path);
    ASSERT_TRUE(target_entry.type() == typeid(Base::Quantity));
    auto target_quant = App::any_cast<Base::Quantity>(target_entry);
    auto target_value = target_quant.getValue();
    auto target_unit = target_quant.getUnit().getString();

    auto verify_quant = Base::Quantity::parse(target_text);

    EXPECT_EQ(target_quant, verify_quant) << ""
        "expecting equal: source_text='" + source_text + "' target_text='" + target_text + "'"
        "instead produced: target_value='" + std::to_string(target_value) + "' target_unit='" + target_unit + "'"
    ;
}

TEST(PropertyExpressionEngineCopyTest, copiesAnExpressionIndependently)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const auto name = application.getUniqueDocumentName("ExpressionCopy");
    auto* document = application.newDocument(name.c_str());
    ASSERT_NE(document, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(name.c_str()); });
    auto* object = document->addObject<App::FeatureTest>("CopySource");
    ASSERT_NE(object, nullptr);
    const auto target = App::ObjectIdentifier::parse(object, "Float");
    object->setExpression(target, std::shared_ptr<App::Expression>(App::Expression::parse(object, "4")));

    {
        std::unique_ptr<App::Property> snapshot(object->ExpressionEngine.Copy());
        auto* copied = dynamic_cast<App::PropertyExpressionEngine*>(snapshot.get());
        ASSERT_NE(copied, nullptr);
        const auto originalExpressions = object->ExpressionEngine.getExpressions();
        const auto copiedExpressions = copied->getExpressions();
        ASSERT_EQ(originalExpressions.size(), 1U);
        ASSERT_EQ(copiedExpressions.size(), 1U);
        const auto* original = originalExpressions.begin()->second;
        const auto* duplicate = copiedExpressions.begin()->second;
        ASSERT_NE(original, nullptr);
        ASSERT_NE(duplicate, nullptr);
        EXPECT_NE(original, duplicate);
        EXPECT_EQ(original->toString(), duplicate->toString());
    }

    object->ExpressionEngine.execute();
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 4.0);

    document->openTransaction("Expression edit");
    object->setExpression(target, std::shared_ptr<App::Expression>(App::Expression::parse(object, "8")));
    document->commitTransaction();
    ASSERT_TRUE(document->undo());
    object->ExpressionEngine.execute();
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 4.0);
}

TEST(PropertyExpressionEngineCopyTest, freesAllocatedCopyWhenExpressionCopyThrows)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const auto name = application.getUniqueDocumentName("ExpressionCopyThrow");
    auto* document = application.newDocument(name.c_str());
    ASSERT_NE(document, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(name.c_str()); });
    auto* object = document->addObject<App::FeatureTest>("CopyThrowSource");
    ASSERT_NE(object, nullptr);

    auto tracker = std::make_shared<CopyTracker>();
    const auto floatPath = App::ObjectIdentifier::parse(object, "Float");
    const auto integerPath = App::ObjectIdentifier::parse(object, "Integer");
    object->setExpression(floatPath, std::make_shared<CopyTrackingExpression>(object, 4.0, tracker));
    object->setExpression(integerPath, std::make_shared<CopyTrackingExpression>(object, 8.0, tracker));

    ASSERT_EQ(tracker->copiesCreated, tracker->copiesDestroyed);
    tracker->copiesCreated = 0;
    tracker->copiesDestroyed = 0;
    tracker->relabelsOnOriginals = 0;
    tracker->relabelsOnCopies = 0;
    tracker->throwOnCopy = true;
    tracker->throwAtCopyNumber = 2;
    EXPECT_THROW(static_cast<void>(object->ExpressionEngine.Copy()), Base::RuntimeError);
    EXPECT_EQ(tracker->copiesCreated, 1);
    EXPECT_EQ(tracker->copiesDestroyed, 1);

    document->Label.setValue(name + "_Relabeled");
    EXPECT_EQ(tracker->relabelsOnOriginals, 2);
    EXPECT_EQ(tracker->relabelsOnCopies, 0);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
TEST(PropertyExpressionContainerRegistrationDeathTest, rollsBackAndRetriesOnSignalConnectFailure)
{
    const auto oldStyle = GTEST_FLAG_GET(death_test_style);
    const auto restoreStyle = qScopeGuard([&] { GTEST_FLAG_SET(death_test_style, oldStyle); });
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    ASSERT_EXIT(
        ([] {
            tests::initApplication();
            auto& application = App::GetApplication();
            const auto relabelBefore = application.signalRelabelDocument.num_slots();
            const auto renameBefore = application.signalRenameDynamicProperty.num_slots();
            const auto moveBefore = application.signalMoveDynamicProperty.num_slots();
            const auto undoBefore = application.signalUndoDocument.num_slots();

            static std::atomic<int> hookCalls {0};
            hookCalls.store(0, std::memory_order_release);
            App::registerExpressionContainerUndoConnectTestHook([] {
                if (hookCalls.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    throw Base::RuntimeError("Injected undo signal connect failure");
                }
            });
            const auto clearHook = qScopeGuard([] {
                App::registerExpressionContainerUndoConnectTestHook(nullptr);
            });

            EXPECT_THROW(
                {
                    ProbeExpressionContainer failed;
                    (void)failed;
                },
                Base::RuntimeError);
            EXPECT_EQ(hookCalls.load(std::memory_order_acquire), 1);
            EXPECT_EQ(application.signalRelabelDocument.num_slots(), relabelBefore);
            EXPECT_EQ(application.signalRenameDynamicProperty.num_slots(), renameBefore);
            EXPECT_EQ(application.signalMoveDynamicProperty.num_slots(), moveBefore);
            EXPECT_EQ(application.signalUndoDocument.num_slots(), undoBefore);

            {
                ProbeExpressionContainer retried;
                (void)retried;
            }
            EXPECT_EQ(hookCalls.load(std::memory_order_acquire), 2);
            EXPECT_EQ(application.signalRelabelDocument.num_slots(), relabelBefore + 1U);
            EXPECT_EQ(application.signalRenameDynamicProperty.num_slots(), renameBefore + 1U);
            EXPECT_EQ(application.signalMoveDynamicProperty.num_slots(), moveBefore + 1U);
            EXPECT_EQ(application.signalUndoDocument.num_slots(), undoBefore + 1U);

            {
                ProbeExpressionContainer second;
                (void)second;
            }
            EXPECT_EQ(hookCalls.load(std::memory_order_acquire), 2);
            EXPECT_EQ(application.signalRelabelDocument.num_slots(), relabelBefore + 1U);
            EXPECT_EQ(application.signalRenameDynamicProperty.num_slots(), renameBefore + 1U);
            EXPECT_EQ(application.signalMoveDynamicProperty.num_slots(), moveBefore + 1U);
            EXPECT_EQ(application.signalUndoDocument.num_slots(), undoBefore + 1U);

            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        }()),
        ::testing::ExitedWithCode(0),
        "");
}
#endif

class CrossDocumentExpressionRecomputeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _directory = std::filesystem::temp_directory_path()
            / ("fc-xdoc-expr-"
               + std::to_string(
                   std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(_directory);
        _sourceName = App::GetApplication().getUniqueDocumentName("QA_Hole");
        _drivenName = App::GetApplication().getUniqueDocumentName("QA_Driven");
        _source = App::GetApplication().newDocument(_sourceName.c_str(), "sourceUser");
        _driven = App::GetApplication().newDocument(_drivenName.c_str(), "drivenUser");
        _sourceObject = _source->addObject<App::FeatureTest>("Dims");
        _drivenObject = _driven->addObject<App::FeatureTest>("Pad");
        ASSERT_NE(_sourceObject, nullptr);
        ASSERT_NE(_drivenObject, nullptr);
        _sourceObject->Float.setValue(6.0);
        _drivenObject->Float.setValue(10.0);
        ASSERT_TRUE(_source->saveAs((_directory / "qa_hole.FCStd").string().c_str()));
        ASSERT_TRUE(_driven->saveAs((_directory / "qa_driven.FCStd").string().c_str()));
        const std::string expression =
            _sourceName + "#" + _sourceObject->getNameInDocument() + ".Float";
        _drivenObject->setExpression(
            App::ObjectIdentifier(_drivenObject->Float),
            std::shared_ptr<App::Expression>(
                App::Expression::parse(_drivenObject, expression)));
    }

    void TearDown() override
    {
        if (App::GetApplication().getDocument(_drivenName.c_str())) {
            App::GetApplication().closeDocument(_drivenName.c_str());
        }
        if (App::GetApplication().getDocument(_sourceName.c_str())) {
            App::GetApplication().closeDocument(_sourceName.c_str());
        }
        std::error_code error;
        std::filesystem::remove_all(_directory, error);
    }

    std::filesystem::path _directory;
    std::string _sourceName;
    std::string _drivenName;
    App::Document* _source {};
    App::Document* _driven {};
    App::FeatureTest* _sourceObject {};
    App::FeatureTest* _drivenObject {};
};

TEST_F(CrossDocumentExpressionRecomputeTest, openSourceDocumentDrivesTheDependentValue)
{
    _drivenObject->touch();
    EXPECT_NO_THROW(static_cast<void>(_driven->recompute()));
    EXPECT_FALSE(_drivenObject->isError());
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);

    _sourceObject->Float.setValue(9.0);
    _drivenObject->touch();
    EXPECT_NO_THROW(static_cast<void>(_driven->recompute()));
    EXPECT_FALSE(_drivenObject->isError());
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 9.0);
}

TEST_F(CrossDocumentExpressionRecomputeTest, sourceDestructionClearsBothPrimedCaches)
{
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_drivenObject->getOutList().empty());
    ASSERT_FALSE(_drivenObject->getOutListProp().empty());
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::Structural;
    const auto result = _source->collaborationService().commitCompatibilityMutationWithPolicy(
        mutation, [&] { _source->removeObject("Dims"); },
        App::CollaborationCompatibilityRecomputePolicy::Deferred);
    ASSERT_TRUE(result.committed()) << result.message;
    ASSERT_EQ(_source->getObject("Dims"), nullptr);
    _source->clearUndos();
    _sourceObject = nullptr;
    // Do not dereference stale pointers on the unfixed build. The fixed build
    // must reach recompute after the source has actually been destroyed.
    ASSERT_TRUE(_drivenObject->getOutList().empty());
    ASSERT_TRUE(_drivenObject->getOutListProp().empty());
    EXPECT_NO_THROW(static_cast<void>(_driven->recompute()));
    EXPECT_TRUE(_drivenObject->isError());
    EXPECT_EQ(_drivenObject->ExpressionEngine.numExpressions(), 1U);
}

TEST_F(CrossDocumentExpressionRecomputeTest, ordinaryDeletionKeepsForeignTransactionCapture)
{
    int notifications = 0;
    auto connection = _driven->signalChangedObject.connect(
        [&](const App::DocumentObject& owner, const App::Property& property) {
            if (&owner == _drivenObject && &property == &_drivenObject->ExpressionEngine) {
                ++notifications;
            }
        });
    _driven->openTransaction("Record foreign expression retirement");
    _source->removeObject("Dims");
    _sourceObject = nullptr;
    _driven->commitTransaction();
    EXPECT_GT(notifications, 0);
    EXPECT_EQ(_driven->getAvailableUndoNames(),
              std::vector<std::string>({"Record foreign expression retirement"}));
    EXPECT_TRUE(_drivenObject->getOutList().empty());
    EXPECT_TRUE(_drivenObject->getOutListProp().empty());
    EXPECT_EQ(_drivenObject->ExpressionEngine.numExpressions(), 1U);
}

TEST_F(CrossDocumentExpressionRecomputeTest, deletionUndoRedoRestoresForeignDependency)
{
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    _source->openTransaction("Delete external source");
    _source->removeObject("Dims");
    _source->commitTransaction();
    ASSERT_TRUE(_source->undo());
    ASSERT_EQ(_source->getObject("Dims"), _sourceObject);
    ASSERT_NE(std::find(_drivenObject->getOutList().begin(),
                        _drivenObject->getOutList().end(), _sourceObject),
              _drivenObject->getOutList().end());
    ASSERT_FALSE(_drivenObject->getOutListProp().empty());
    ASSERT_FALSE(_sourceObject->getInListProp().empty());
    static_cast<void>(_driven->recompute());
    _sourceObject->Float.setValue(19.0);
    static_cast<void>(_source->recompute());
    EXPECT_TRUE(_drivenObject->isTouched());
    static_cast<void>(_driven->recompute());
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 19.0);
    ASSERT_TRUE(_source->redo());
    EXPECT_EQ(_source->getObject("Dims"), nullptr);
    EXPECT_TRUE(_drivenObject->getOutList().empty());
    EXPECT_TRUE(_drivenObject->getOutListProp().empty());
    EXPECT_TRUE(_sourceObject->getInListProp().empty());
    ASSERT_TRUE(_source->undo());
    _sourceObject->Float.setValue(23.0);
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 23.0);
}

// Spreadsheet Cells is a second PropertyExpressionContainer, independent of
// the object's built-in ExpressionEngine. Keep both in the lifecycle repro.
class CrossDocumentSpreadsheetLifecycleTest:
    public CrossDocumentExpressionRecomputeTest,
    public ::testing::WithParamInterface<bool>
{
protected:
    void addSheet()
    {
        Base::PyGILStateLocker gil;
        PyObject* module = PyImport_ImportModule("Spreadsheet");
        if (!module) { PyErr_Print(); }
        ASSERT_NE(module, nullptr);
        Py_DECREF(module);
        sheet = _driven->addObject("Spreadsheet::Sheet", "Bridge");
        ASSERT_NE(sheet, nullptr);
        setCell("=" + _sourceName + "#Dims.Float");
    }

    void setCell(const std::string& value)
    {
        Base::PyGILStateLocker gil;
        Py::Object object(sheet->getPyObject(), true);
        PyObject* result = PyObject_CallMethod(object.ptr(), "set", "ss", "A1", value.c_str());
        if (!result) { PyErr_Print(); }
        ASSERT_NE(result, nullptr);
        Py_DECREF(result);
    }

    App::DocumentObject* sheet {};
};

TEST_P(CrossDocumentSpreadsheetLifecycleTest, atomicDeletionRetiresEveryExpressionContainer)
{
    if (GetParam()) { addSheet(); }
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_driven->mustExecute());
    if (sheet) {
        ASSERT_FALSE(sheet->getOutList().empty());
        static_cast<void>(sheet->getOutListProp());
    }
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::Structural;
    auto result = _source->collaborationService().commitCompatibilityMutationWithPolicy(
        mutation, [&] { _source->removeObject("Dims"); },
        App::CollaborationCompatibilityRecomputePolicy::Deferred);
    ASSERT_TRUE(result.committed()) << result.message;
    ASSERT_EQ(_source->getObject("Dims"), nullptr);
    EXPECT_TRUE(_drivenObject->getOutList().empty());
    if (sheet) {
        EXPECT_TRUE(sheet->getOutList().empty());
        EXPECT_TRUE(sheet->getOutListProp().empty());
    }
    ASSERT_TRUE(_source->undo());
    ASSERT_EQ(_source->getObject("Dims"), _sourceObject);
    if (sheet) { EXPECT_FALSE(sheet->getOutList().empty()); }
    _sourceObject->Float.setValue(18);
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 18);
    if (sheet) {
        Base::PyGILStateLocker gil;
        Py::Object object(sheet->getPyObject(), true);
        Py::Object value(PyObject_GetAttrString(object.ptr(), "A1"), true);
        ASSERT_FALSE(value.isNull());
        EXPECT_DOUBLE_EQ(PyFloat_AsDouble(value.ptr()), 18);
        ASSERT_FALSE(PyErr_Occurred());
    }
    ASSERT_TRUE(_source->redo());
    ASSERT_EQ(_source->getObject("Dims"), nullptr);
    if (sheet) { EXPECT_TRUE(sheet->getOutList().empty()); }
}

TEST_P(CrossDocumentSpreadsheetLifecycleTest, terminalSheetErrorAllowsExpressionRepair)
{
    addSheet();
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_driven->mustExecute());
    ASSERT_TRUE(_driven->save());
    if (GetParam()) {
        App::GetApplication().closeDocument(_sourceName.c_str());
        _source = nullptr;
        _sourceObject = nullptr;
        bool error = false;
        _driven->recompute({}, true, &error);
        ASSERT_TRUE(error);
        ASSERT_TRUE(sheet->isError());
        {
            Base::PyGILStateLocker gil;
            Py::Object object(sheet->getPyObject(), true);
            Py::Object dirty(PyObject_CallMethod(object.ptr(), "getDirtyCells", nullptr), true);
            ASSERT_FALSE(dirty.isNull());
            EXPECT_EQ(PyList_Size(dirty.ptr()), 0)
                << "settled cell errors must retain diagnostics without pending cell work";
        }
        ASSERT_FALSE(_driven->recomputeCoordinator().hasPendingWork());
    }
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = _drivenObject->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*_drivenObject);
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] {
            // A read-only copy retains the owner's pointer; destroying that
            // detached property must not request work on the canonical sheet.
            const std::unique_ptr<App::Property> cellsSnapshot(
                sheet->getPropertyByName("cells")->Copy());
            _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float), nullptr);
            _drivenObject->Float.setValue(21);
        });
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_FALSE(_driven->getMutationReadiness().quarantined);
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 21);
    EXPECT_FALSE(sheet->isTouched()) << "unchanged terminal errors must be settled before postflight";
    mutation.objectName = sheet->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*sheet);
    const auto repaired = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] { setCell("24"); });
    EXPECT_TRUE(repaired.committed()) << repaired.message;
    EXPECT_FALSE(sheet->isError());
    EXPECT_FALSE(_driven->mustExecute());
}

TEST_P(CrossDocumentSpreadsheetLifecycleTest, sheetOnlyUndoAdmissionRetainsHistory)
{
    _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float), nullptr);
    addSheet();
    if (GetParam()) { setCell("=hiddenref(" + _sourceName + "#Dims.Float)"); }
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::Structural;
    auto result = _source->collaborationService().commitCompatibilityMutationWithPolicy(
        mutation, [&] { _source->removeObject("Dims"); },
        App::CollaborationCompatibilityRecomputePolicy::Deferred);
    ASSERT_TRUE(result.committed()) << result.message;
    const auto undos = _source->getAvailableUndoNames();
    const auto redos = _source->getAvailableRedoNames();
    _driven->setStatus(App::Document::Recomputing, true);
    bool refused = false;
    try { refused = !_source->undo(); }
    catch (const Base::Exception& error) {
        refused = true;
        EXPECT_NE(std::string(error.what()).find("dependent document"), std::string::npos);
    }
    _driven->setStatus(App::Document::Recomputing, false);
    EXPECT_TRUE(refused);
    EXPECT_EQ(_source->getAvailableUndoNames(), undos);
    EXPECT_EQ(_source->getAvailableRedoNames(), redos);
    ASSERT_EQ(_source->getObject("Dims"), nullptr);
    ASSERT_TRUE(_source->undo());
    std::vector<App::DocumentObject*> links;
    auto* cells = dynamic_cast<App::PropertyLinkBase*>(sheet->getPropertyByName("cells"));
    ASSERT_NE(cells, nullptr);
    cells->getLinks(links, true);
    EXPECT_EQ(links, std::vector<App::DocumentObject*>({_sourceObject}));
}

TEST_P(CrossDocumentSpreadsheetLifecycleTest, terminalErrorDoesNotDiscardFreshDirtyCell)
{
    addSheet();
    App::DocumentObject* fresh = GetParam() ? sheet
        : _driven->addObject("Spreadsheet::Sheet", "Fresh");
    {
        Base::PyGILStateLocker gil;
        Py::Object object(fresh->getPyObject(), true);
        PyObject* result = PyObject_CallMethod(object.ptr(), "set", "ss", "B1", "42");
        ASSERT_NE(result, nullptr);
        Py_DECREF(result);
    }
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    App::GetApplication().closeDocument(_sourceName.c_str());
    _source = nullptr;
    _sourceObject = nullptr;
    bool error = false;
    _driven->recompute({}, true, &error);
    ASSERT_TRUE(error);
    ASSERT_TRUE(sheet->isError());
    ASSERT_TRUE(sheet->isTouched());
    // Make the evaluated output stale without changing its cell expression.
    // touchCells only changes the dirty-cell cache, with no undo record.
    auto* property = fresh->getPropertyByName("B1");
    ASSERT_NE(property, nullptr);
    if (auto* output = dynamic_cast<App::PropertyInteger*>(property)) {
        output->setValue(99);
    }
    else {
        auto* floatOutput = dynamic_cast<App::PropertyFloat*>(property);
        ASSERT_NE(floatOutput, nullptr) << property->getTypeId().getName();
        floatOutput->setValue(99);
    }
    if (fresh != sheet) { fresh->purgeTouched(); }
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = fresh->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*fresh);
    App::DocumentRecomputeId firstRecompute = 0;
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] {
            firstRecompute = nextRecomputeId(*_driven);
            Base::PyGILStateLocker gil;
            Py::Object object(fresh->getPyObject(), true);
            PyObject* result = PyObject_CallMethod(object.ptr(), "touchCells", "s", "B1");
            ASSERT_NE(result, nullptr);
            Py_DECREF(result);
            ASSERT_TRUE(fresh->mustExecute());
        });
    if (fresh == sheet) {
        EXPECT_TRUE(executedFailureSince(*_driven, firstRecompute, sheet->getNameInDocument()));
        EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed) << result.message;
        EXPECT_NE(result.message.find("document recompute reported an object error"), std::string::npos)
            << result.message;
    }
    else {
        ASSERT_TRUE(result.committed()) << result.message;
        Base::PyGILStateLocker gil;
        Py::Object object(fresh->getPyObject(), true);
        Py::Object value(PyObject_GetAttrString(object.ptr(), "B1"), true);
        ASSERT_FALSE(value.isNull());
        EXPECT_DOUBLE_EQ(PyFloat_AsDouble(value.ptr()), 42);
        EXPECT_FALSE(fresh->mustExecute());
    }
    EXPECT_FALSE(_driven->getMutationReadiness().quarantined);
}

INSTANTIATE_TEST_SUITE_P(Round25, CrossDocumentSpreadsheetLifecycleTest, ::testing::Bool(),
    [](const auto& info) { return info.param ? "Defect" : "Happy"; });

class CrossDocumentReplayAdmissionTest:
    public CrossDocumentExpressionRecomputeTest,
    public ::testing::WithParamInterface<bool>
{};

TEST_P(CrossDocumentReplayAdmissionTest, busyDependentDoesNotConsumeHistory)
{
    auto* surviving = _source->addObject<App::FeatureTest>("Surviving");
    surviving->Float.setValue(2.0);
    _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float),
        std::shared_ptr<App::Expression>(App::Expression::parse(_drivenObject,
            _sourceName + "#Dims.Float + " + _sourceName + "#Surviving.Float")));
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    App::DocumentObject* replaySource = _sourceObject;
    _source->openTransaction(GetParam() ? "Delete source" : "Add source");
    if (GetParam()) {
        _source->removeObject("Dims");
    }
    else {
        replaySource = _source->addObject<App::FeatureTest>("Added");
        _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float),
            std::shared_ptr<App::Expression>(App::Expression::parse(_drivenObject,
                _sourceName + "#Added.Float + " + _sourceName + "#Surviving.Float")));
    }
    _source->commitTransaction();
    if (GetParam()) {
        ASSERT_TRUE(_source->undo());
    }
    const auto undos = _source->getAvailableUndoNames();
    const auto redos = _source->getAvailableRedoNames();
    const auto value = _drivenObject->Float.getValue();
    _driven->setStatus(App::Document::Recomputing, true);
    bool refused = false;
    try {
        refused = !(GetParam() ? _source->redo() : _source->undo());
    }
    catch (const Base::Exception& error) {
        refused = true;
        EXPECT_NE(std::string(error.what()).find("dependent document"), std::string::npos);
    }
    _driven->setStatus(App::Document::Recomputing, false);
    EXPECT_TRUE(refused);
    EXPECT_EQ(_source->getAvailableUndoNames(), undos);
    EXPECT_EQ(_source->getAvailableRedoNames(), redos);
    EXPECT_EQ(_source->getObject(GetParam() ? "Dims" : "Added"),
              replaySource);
    EXPECT_EQ(_source->getObject("Surviving"), surviving);
    EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), value);
    // Only retry when history was retained, so the unfixed test cannot assert
    // inside redo() on an empty history stack.
    ASSERT_EQ(_source->getAvailableRedoNames(), redos);
    ASSERT_EQ(_source->getAvailableUndoNames(), undos);
    EXPECT_TRUE(GetParam() ? _source->redo() : _source->undo());
    EXPECT_EQ(_source->getObject(GetParam() ? "Dims" : "Added"), nullptr);
}

INSTANTIATE_TEST_SUITE_P(ExternalSource, CrossDocumentReplayAdmissionTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Redo" : "Undo"; });

TEST_F(CrossDocumentExpressionRecomputeTest, hiddenSourceRemovalWaitsForInFlightCompletion)
{
    _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float),
        std::shared_ptr<App::Expression>(App::Expression::parse(_drivenObject,
            "hiddenref(" + _sourceName + "#Dims.Float)")));
    auto* worker = _driven->addObject<App::FeatureTestColumn>("Worker");
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    std::vector<App::DocumentObject*> hiddenLinks;
    _drivenObject->ExpressionEngine.getLinks(hiddenLinks, true);
    ASSERT_EQ(hiddenLinks, std::vector<App::DocumentObject*>({_sourceObject}));
    ASSERT_TRUE(_drivenObject->getOutList().empty());
    auto pending = _driven->recomputeAsync({worker}, true, 0, App::RecomputeVenue::Isolated);
    ASSERT_TRUE(_driven->recomputeCoordinator().hasPendingWork());
    bool refused = false;
    try { _source->removeObject("Dims"); }
    catch (const Base::Exception& error) {
        refused = true;
        EXPECT_NE(std::string(error.what()).find("dependent document"), std::string::npos);
    }
    EXPECT_TRUE(refused);
    EXPECT_EQ(_source->getObject("Dims"), _sourceObject);
    const auto completed = pending->wait(tests::scaledTimeout(std::chrono::seconds(30)));
    EXPECT_EQ(completed.state, App::DocumentRecomputeState::Completed);
    ASSERT_FALSE(_driven->recomputeCoordinator().hasPendingWork());
    if (!refused) { _sourceObject = nullptr; return; }
    EXPECT_FALSE(_sourceObject->testStatus(App::ObjectStatus::Remove));
    EXPECT_NO_THROW(_source->removeObject("Dims"));
    EXPECT_EQ(_source->getObject("Dims"), nullptr);
    _sourceObject = nullptr;
    hiddenLinks.clear();
    _drivenObject->ExpressionEngine.getLinks(hiddenLinks, true);
    EXPECT_TRUE(hiddenLinks.empty());
    EXPECT_EQ(_drivenObject->ExpressionEngine.numExpressions(), 1U);
}

// Source pins must end with evaluation; deletion must invalidate, not erase,
// a surviving external expression, so clearing it can repair the dependent.
class CrossDocumentSourceDeletionTest:
    public CrossDocumentExpressionRecomputeTest,
    public ::testing::WithParamInterface<bool>
{};

TEST_P(CrossDocumentSourceDeletionTest, settledSourceCanBeDeleted)
{
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_NO_THROW(_source->addObject("App::FeatureTest", "AfterEvaluation"));
    if (!GetParam()) {
        _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float), nullptr);
        static_cast<void>(_driven->recompute());
    }
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::Structural;
    const auto result = _source->collaborationService().commitCompatibilityMutationWithPolicy(
        mutation, [&] { _source->removeObject("Dims"); },
        App::CollaborationCompatibilityRecomputePolicy::Deferred);
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(_source->getObject("Dims"), nullptr);
    EXPECT_NO_THROW(_source->addObject("App::FeatureTest", "AfterDeletion"));
    if (!result.committed()) {
        ASSERT_NE(_source->getObject("Dims"), nullptr);
        EXPECT_FALSE(_source->getObject("Dims")->testStatus(App::ObjectStatus::Remove));
        return;
    }
    _sourceObject = nullptr;
    if (GetParam()) {
        EXPECT_EQ(_drivenObject->ExpressionEngine.getExpressions().size(), 1U);
        EXPECT_TRUE(_drivenObject->isTouched());
        static_cast<void>(_driven->recompute());
        EXPECT_TRUE(_drivenObject->isError());
        _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float), nullptr);
        _drivenObject->Float.setValue(12);
        static_cast<void>(_driven->recompute());
        EXPECT_FALSE(_drivenObject->isError());
        EXPECT_DOUBLE_EQ(_drivenObject->Float.getValue(), 12);
    }
}

TEST_F(CrossDocumentExpressionRecomputeTest, failedRemovalDoesNotLeaveRecursiveDeletionFlag)
{
    _drivenObject->setExpression(App::ObjectIdentifier(_drivenObject->Float), nullptr);
    auto connection = _source->signalDeletedObject.connect([](const App::DocumentObject&) {
        throw std::runtime_error("injected removal failure");
    });
    EXPECT_THROW(_source->removeObject("Dims"), std::runtime_error);
    ASSERT_EQ(_source->getObject("Dims"), _sourceObject);
    EXPECT_FALSE(_sourceObject->testStatus(App::ObjectStatus::Remove));
    connection.disconnect();
    EXPECT_NO_THROW(_source->removeObject("Dims"));
    EXPECT_EQ(_source->getObject("Dims"), nullptr);
    _sourceObject = nullptr;
}

TEST_F(CrossDocumentExpressionRecomputeTest, sourceRemovalWhileDependentRecomputesRaisesAndCanRetry)
{
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    _driven->setStatus(App::Document::Recomputing, true);
    try {
        _source->removeObject("Dims");
        FAIL() << "removed an external source during dependent recompute";
    }
    catch (const Base::Exception& error) {
        EXPECT_NE(std::string(error.what()).find("dependent document"), std::string::npos)
            << error.what();
    }
    _driven->setStatus(App::Document::Recomputing, false);
    ASSERT_EQ(_source->getObject("Dims"), _sourceObject);
    EXPECT_FALSE(_sourceObject->testStatus(App::ObjectStatus::Remove));
    EXPECT_NO_THROW(_source->removeObject("Dims"));
    EXPECT_EQ(_source->getObject("Dims"), nullptr);
    _sourceObject = nullptr;
}

INSTANTIATE_TEST_SUITE_P(Round24, CrossDocumentSourceDeletionTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
        return info.param ? "DefectActiveBinding" : "HappyClearedBinding";
    });

TEST_F(CrossDocumentExpressionRecomputeTest,
       collaborativeCommitTellsTheCallerToRecomputeDirectly)
{
    // FeatureTest opts out of worker recompute, so it never reaches the
    // closure check. A worker-capable object with a cross-document input does.
    auto* sourceColumn = _source->addObject<App::FeatureTestColumn>("Column");
    auto* drivenColumn = _driven->addObject<App::FeatureTestColumn>("DrivenColumn");
    ASSERT_NE(sourceColumn, nullptr);
    ASSERT_NE(drivenColumn, nullptr);
    ASSERT_TRUE(drivenColumn->canRecomputeOnWorker());
    sourceColumn->Value.setValue(6);
    drivenColumn->Value.setValue(10);
    EXPECT_NO_THROW(static_cast<void>(_source->recompute()));
    _drivenObject->touch();
    EXPECT_NO_THROW(static_cast<void>(_driven->recompute()));
    ASSERT_FALSE(_driven->mustExecute());

    const std::string expression =
        _sourceName + "#" + sourceColumn->getNameInDocument() + ".Value";
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::Structural;
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation,
        [&] {
            drivenColumn->setExpression(
                App::ObjectIdentifier(drivenColumn->Value),
                std::shared_ptr<App::Expression>(
                    App::Expression::parse(drivenColumn, expression)));
        });

    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed) << result.message;
    EXPECT_NE(result.message.find("unresolved cross-document dependency"), std::string::npos)
        << result.message;
    EXPECT_NE(result.message.find("outside this collaborative commit"), std::string::npos)
        << result.message;
    EXPECT_EQ(drivenColumn->Value.getValue(), 10);
    EXPECT_TRUE(drivenColumn->ExpressionEngine.getExpressions().empty());

    drivenColumn->setExpression(
        App::ObjectIdentifier(drivenColumn->Value),
        std::shared_ptr<App::Expression>(
            App::Expression::parse(drivenColumn, expression)));
    drivenColumn->touch();
    EXPECT_NO_THROW(static_cast<void>(_driven->recompute()));
    EXPECT_FALSE(drivenColumn->isError());
    EXPECT_EQ(drivenColumn->Value.getValue(), 6);
}

TEST_F(CrossDocumentExpressionRecomputeTest, closedSourceDocumentReportsUnresolvedLink)
{
    EXPECT_EQ(_driven->recompute(), 1);
    ASSERT_DOUBLE_EQ(_drivenObject->Float.getValue(), 6.0);

    App::GetApplication().closeDocument(_sourceName.c_str());
    _source = nullptr;
    _sourceObject = nullptr;

    // The expression still names the closed document. Recompute must report
    // that unresolved link instead of walking the destroyed object.
    EXPECT_NO_THROW(static_cast<void>(
        _driven->recompute(std::vector<App::DocumentObject*>(), true)));
    EXPECT_TRUE(_drivenObject->isError());
    const char* diagnostic = _driven->getErrorDescription(_drivenObject);
    ASSERT_NE(diagnostic, nullptr);
    const std::string diagnosticText(diagnostic);
    EXPECT_NE(diagnosticText.find("not found"), std::string::npos) << diagnosticText;
    EXPECT_NE(diagnosticText.find(_sourceName), std::string::npos) << diagnosticText;

    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = _drivenObject->getNameInDocument();
    const auto committed = _driven->collaborationService().commitCompatibilityMutation(
        mutation,
        [this] {
            _drivenObject->touch();
        });
    EXPECT_NE(committed.status, App::DocumentCommitStatus::RollbackFailed) << committed.message;
    EXPECT_TRUE(_drivenObject->isError());
    diagnostic = _driven->getErrorDescription(_drivenObject);
    ASSERT_NE(diagnostic, nullptr);
    EXPECT_NE(std::string(diagnostic).find("not found"), std::string::npos) << diagnostic;

    // A later open of a copy under whatever name the file restores must not
    // resurrect the destroyed object pointer.
    const auto copyPath = _directory / "qa_hole_good.FCStd";
    std::filesystem::copy_file(_directory / "qa_hole.FCStd", copyPath);
    auto* reopened = App::GetApplication().openDocument(copyPath.string().c_str());
    ASSERT_NE(reopened, nullptr);
    EXPECT_NO_THROW(static_cast<void>(
        _driven->recompute(std::vector<App::DocumentObject*>(), true)));
    if (std::string(reopened->getName()) != _sourceName) {
        EXPECT_TRUE(_drivenObject->isError());
    }

    if (App::GetApplication().getDocument(reopened->getName())) {
        App::GetApplication().closeDocument(reopened->getName());
    }
}

class ClosedSourceRepairTest:
    public CrossDocumentExpressionRecomputeTest,
    public ::testing::WithParamInterface<bool>
{
protected:
    void checkFailedEdit(bool purge);
};

void ClosedSourceRepairTest::checkFailedEdit(bool purge)
{
    _driven->removeObject(_drivenObject->getNameInDocument());
    _source->removeObject(_sourceObject->getNameInDocument());
    auto* source = _source->addObject<App::FeatureTestColumn>("SourceColumn");
    auto* driven = _driven->addObject<App::FeatureTestColumn>("DrivenColumn");
    source->Column.setValue("C");
    driven->setExpression(App::ObjectIdentifier(driven->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            driven, _sourceName + "#SourceColumn.Column")));
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_driven->mustExecute());
    if (GetParam()) {
        App::GetApplication().closeDocument(_sourceName.c_str());
        _source = nullptr;
        _sourceObject = nullptr;
        bool error = false;
        _driven->recompute({}, true, &error);
        ASSERT_TRUE(error);
        ASSERT_TRUE(driven->isError());
        // Match the settled GUI boundary: the error persists without pending work.
        if (purge) { _driven->purgeTouched(); }
        else { ASSERT_TRUE(driven->isTouched()); }
    }
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = driven->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*driven);
    App::DocumentRecomputeId firstRecompute = 0;
    auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] {
            firstRecompute = nextRecomputeId(*_driven);
            driven->touch();
        });
    EXPECT_EQ(result.status, GetParam() ? App::DocumentCommitStatus::RecomputeFailed
                                       : App::DocumentCommitStatus::Committed)
        << result.message;
    if (GetParam()) {
        EXPECT_TRUE(executedFailureSince(*_driven, firstRecompute, driven->getNameInDocument()));
        // This diagnostic is produced only after the authoritative recompute
        // reports an object error, rather than a pending-work guard refusing it.
        EXPECT_NE(result.message.find("document recompute reported an object error"), std::string::npos)
            << result.message;
        EXPECT_NE(result.message.find(_sourceName), std::string::npos) << result.message;
    }
    EXPECT_FALSE(_driven->getMutationReadiness().quarantined);
    result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] {
            driven->setExpression(App::ObjectIdentifier(driven->Column), nullptr);
            driven->Column.setValue("D");
        });
    EXPECT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_FALSE(driven->isError());
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("D"));
}

TEST_P(ClosedSourceRepairTest, failedEditDoesNotFenceExpressionRepair)
{
    checkFailedEdit(true);
}

TEST_P(ClosedSourceRepairTest, repeatedTouchExecutesAndFailsWithoutPurging)
{
    checkFailedEdit(false);
}

INSTANTIATE_TEST_SUITE_P(SourceLifecycle, ClosedSourceRepairTest,
                        ::testing::Bool(),
                        [](const auto& info) { return info.param ? "ClosedSource" : "OpenSource"; });

class CrossDocumentUnrelatedMutationTest:
    public CrossDocumentExpressionRecomputeTest,
    public ::testing::WithParamInterface<bool>
{};

TEST_P(CrossDocumentUnrelatedMutationTest, settledBindingAllowsUnrelatedCollaborativeEdit)
{
    auto* source = (GetParam() ? _source : _driven)
        ->addObject<App::FeatureTestColumn>("SourceColumn");
    auto* driven = _driven->addObject<App::FeatureTestColumn>("DrivenColumn");
    auto* unrelated = _driven->addObject<App::FeatureTestColumn>("UnrelatedColumn");
    auto* group = _driven->addObject<App::DocumentObjectGroup>("Group");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(driven, nullptr);
    ASSERT_NE(unrelated, nullptr);
    ASSERT_NE(group, nullptr);
    source->Column.setValue("C");
    const std::string expression =
        (GetParam() ? _sourceName + "#" : "") + "SourceColumn.Column";
    driven->setExpression(
        App::ObjectIdentifier(driven->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(driven, expression)));
    ASSERT_FALSE(group->addObject(driven).empty());
    ASSERT_FALSE(group->addObject(unrelated).empty());
    // The shared container connects the edited and driven objects, as a
    // PartDesign Body does for a pad and an unrelated sketch.
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_driven->mustExecute());
    ASSERT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
    // Eager commits still settle edits when the human has disabled automatic
    // recompute. That override must not force clean, unrelated bindings.
    _driven->setStatus(App::Document::SkipRecompute, true);

    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = unrelated->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*unrelated);
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] { unrelated->Column.setValue("D"); });

    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(unrelated->Column.getStrValue(), "D");
    EXPECT_EQ(unrelated->Value.getValue(), App::decodeColumn("D"));
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
    EXPECT_EQ(driven->ExpressionEngine.getExpressions().size(), 1U);
    EXPECT_FALSE(_driven->mustExecute());
    EXPECT_TRUE(_driven->testStatus(App::Document::SkipRecompute));
}

INSTANTIATE_TEST_SUITE_P(
    Round21,
    CrossDocumentUnrelatedMutationTest,
    ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
        return info.param ? "DefectCrossDocument" : "HappySameDocument";
    });

// A profile edit makes the directly bound feature dirty. A separate object
// sharing only a group (Round21 above) leaves that feature clean.
TEST_P(CrossDocumentUnrelatedMutationTest, profileEditReexecutesDirectlyBoundFeature)
{
    auto* source = (GetParam() ? _source : _driven)
        ->addObject<App::FeatureTestColumn>("SourceColumn");
    auto* profile = _driven->addObject<App::FeatureTestColumn>("Profile");
    auto* driven = _driven->addObject<App::FeatureTestColumn>("DrivenColumn");
    auto* profileLink = dynamic_cast<App::PropertyLink*>(
        driven->addDynamicProperty("App::PropertyLink", "Profile"));
    ASSERT_NE(profileLink, nullptr);
    profileLink->setValue(profile);
    source->Column.setValue("C");
    const std::string expression =
        (GetParam() ? _sourceName + "#" : "") + "SourceColumn.Column";
    driven->setExpression(App::ObjectIdentifier(driven->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(driven, expression)));
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_driven->mustExecute());
    ASSERT_FALSE(driven->ExpressionEngine.isTouched());

    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = profile->getNameInDocument();
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*profile);
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] { profile->Column.setValue("D"); });
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(profile->Value.getValue(), App::decodeColumn("D"));
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
    EXPECT_EQ(driven->ExpressionEngine.getExpressions().size(), 1U);
    EXPECT_FALSE(_driven->mustExecute());

    source->Column.setValue("E");
    if (GetParam()) {
        // Dirty external inputs still need an explicit source recompute.
        const auto unsettled = _driven->collaborationService().commitCompatibilityMutation(
            mutation, [&] { profile->Column.setValue("F"); });
        EXPECT_EQ(unsettled.status, App::DocumentCommitStatus::Busy) << unsettled.message;
        EXPECT_NE(unsettled.message.find("document has pending recompute work outside the prepared operation"),
                  std::string::npos) << unsettled.message;
        EXPECT_EQ(profile->Column.getStrValue(), "D");
    }
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("E"));
    EXPECT_FALSE(_driven->mustExecute());
}


// Exercise both sides of the detached preparation boundary without timing
// sleeps: a clean source at capture can change before the operation applies.
class DerivedExternalExpressionTest: public CrossDocumentExpressionRecomputeTest
{
protected:
    void SetUp() override
    {
        CrossDocumentExpressionRecomputeTest::SetUp();
        source = _source->addObject<App::FeatureTestColumn>("SourceColumn");
        profile = _driven->addObject<App::FeatureTestColumn>("Profile");
        driven = _driven->addObject<App::FeatureTestColumn>("DrivenColumn");
        auto* link = dynamic_cast<App::PropertyLink*>(
            driven->addDynamicProperty("App::PropertyLink", "Profile"));
        ASSERT_NE(link, nullptr);
        link->setValue(profile);
        source->Column.setValue("C");
        driven->setExpression(App::ObjectIdentifier(driven->Column),
            std::shared_ptr<App::Expression>(App::Expression::parse(
                driven, _sourceName + "#SourceColumn.Column")));
        static_cast<void>(_source->recompute());
        static_cast<void>(_driven->recompute());
        ASSERT_FALSE(_source->mustExecute());
        ASSERT_FALSE(_driven->mustExecute());
        ASSERT_TRUE(_source->save());
    }

    App::CollaborativeOperationPreparation prepareOnCurrentThread()
    {
        App::Internal::ensureGenericIsolatedRecomputeRegistered();
        return App::CollaborativeOperationRegistry::instance().prepare(*_driven,
            {std::string(App::GenericIsolatedRecomputeOperationType),
             {{"feature", "DrivenColumn"}, {"force_execution", "1"},
              {"owner_thread_execution", "1"}, {"derived_coordinator_recompute", "1"}}});
    }

    App::CollaborativeOperationPreparation prepare()
    {
        std::optional<App::CollaborativeOperationPreparation> preparation;
        static_cast<void>(_driven->collaborationService().runOnOwnerThread([&] {
            preparation.emplace(prepareOnCurrentThread());
            return true;
        }));
        return std::move(*preparation);
    }

    App::DocumentCommitResult apply(const App::CollaborativeOperation& operation)
    {
        App::CollaborationCompatibilityMutation mutation;
        mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
        mutation.objectName = profile->getNameInDocument();
        mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*profile);
        return _driven->collaborationService().commitCompatibilityMutationWithPolicy(
            mutation, [&] { operation.apply(*_driven); },
            App::CollaborationCompatibilityRecomputePolicy::Deferred);
    }

    void expectRefusal(const App::DocumentCommitResult& result)
    {
        EXPECT_FALSE(result.committed()) << result.message;
        EXPECT_NE(result.message.find("unresolved cross-document dependency"),
                  std::string::npos) << result.message;
        EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
    }

    void expectPreparationRefusal()
    {
        try {
            static_cast<void>(prepare());
            FAIL() << "accepted an unsafe external source";
        }
        catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find("unresolved cross-document dependency"),
                      std::string::npos) << error.what();
        }
    }

    App::FeatureTestColumn* source {};
    App::FeatureTestColumn* profile {};
    App::FeatureTestColumn* driven {};
};

TEST_F(DerivedExternalExpressionTest, successfulEvaluationReleasesSourceRestriction)
{
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    const auto result = apply(*operation);
    ASSERT_TRUE(result.committed()) << result.message;
    // A native structural mutation after evaluation checks that the capture
    // depth returned to zero; retaining the operation must not retain pins.
    ASSERT_NO_THROW(_source->addObject("App::FeatureTest", "AfterEvaluation"));
    EXPECT_NO_THROW(_source->removeObject("AfterEvaluation"));
    EXPECT_EQ(_source->getObject("AfterEvaluation"), nullptr);
}

TEST_F(DerivedExternalExpressionTest, SettledLocalInputCanKeepAnExternalNativeLink)
{
    auto* sourceLink = dynamic_cast<App::PropertyXLink*>(
        profile->addDynamicProperty("App::PropertyXLink", "SourceLink"));
    ASSERT_NE(sourceLink, nullptr);
    sourceLink->setValue(source);
    ASSERT_EQ(sourceLink->getValue(), source);

    profile->Column.setValue("D");
    driven->setExpression(App::ObjectIdentifier(driven->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            driven, "Profile.Column")));
    static_cast<void>(_driven->recompute());

    ASSERT_FALSE(_source->mustExecute());
    ASSERT_FALSE(profile->mustExecute());
    ASSERT_FALSE(_driven->mustExecute());
    ASSERT_FALSE(driven->ExpressionEngine.isTouched());
    ASSERT_EQ(profile->Value.getValue(), App::decodeColumn("D"));
    ASSERT_EQ(driven->Value.getValue(), App::decodeColumn("D"));
    ASSERT_EQ(sourceLink->getValue(), source);

    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    const auto result = apply(*operation);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("D"));

    auto* retainedLink = dynamic_cast<App::PropertyXLink*>(
        profile->getPropertyByName("SourceLink"));
    ASSERT_NE(retainedLink, nullptr);
    EXPECT_EQ(retainedLink, sourceLink);
    EXPECT_EQ(retainedLink->getValue(), source);
}

TEST_F(DerivedExternalExpressionTest, readsSettledValuesThroughTwoExternalDocuments)
{
    auto& application = App::GetApplication();
    const auto upstreamName = application.getUniqueDocumentName("ExternalUpstream");
    auto* upstream = application.newDocument(upstreamName.c_str());
    ASSERT_NE(upstream, nullptr);
    const Base::ScopeGuard closeUpstream([&] {
        application.closeDocument(upstreamName.c_str());
    });
    auto* column = upstream->addObject<App::FeatureTestColumn>("UpstreamColumn");
    ASSERT_NE(column, nullptr);
    column->Column.setValue("C");
    ASSERT_TRUE(upstream->saveAs((_directory / "upstream.FCStd").string().c_str()));
    source->setExpression(App::ObjectIdentifier(source->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            source, upstreamName + "#UpstreamColumn.Column")));
    static_cast<void>(upstream->recompute());
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(_source->mustExecute());
    ASSERT_FALSE(_driven->mustExecute());

    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    auto result = apply(*operation);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));

    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = column->getNameInDocument();
    mutation.stableObjectIdentity = upstream->collaborationObjectIdentity(*column);
    std::promise<void> ownerEntered;
    std::promise<void> releaseOwner;
    auto entered = ownerEntered.get_future();
    auto released = releaseOwner.get_future();
    auto edit = std::async(std::launch::async, [&] {
        return upstream->collaborationService().commitCompatibilityMutationWithPolicy(
            mutation, [&] {
                ownerEntered.set_value();
                released.wait();
                column->Column.setValue("E");
            }, App::CollaborationCompatibilityRecomputePolicy::Deferred);
    });
    std::future<void> pendingPreparation;
    {
        const Base::ScopeGuard allowEdit([&] { releaseOwner.set_value(); });
        const auto timeout = tests::scaledTimeout(std::chrono::seconds(5));
        ASSERT_EQ(entered.wait_for(timeout), std::future_status::ready);
        pendingPreparation = std::async(std::launch::async, [&] { expectPreparationRefusal(); });
        EXPECT_EQ(pendingPreparation.wait_for(timeout), std::future_status::ready);
    }
    pendingPreparation.get();
    result = edit.get();
    ASSERT_TRUE(result.committed()) << result.message;

    ASSERT_FALSE(source->isTouched());
    expectPreparationRefusal();
    static_cast<void>(upstream->recompute());
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());

    preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    operation = preparation.detachedTask(std::stop_token {});
    result = apply(*operation);
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("E"));
}

TEST_F(DerivedExternalExpressionTest, nativeLinkToExpressionSourceRequiresOrdinaryRecompute)
{
    auto* nativeInput = dynamic_cast<App::PropertyXLink*>(
        driven->addDynamicProperty("App::PropertyXLink", "NativeInput"));
    ASSERT_NE(nativeInput, nullptr);
    nativeInput->setValue(source);
    static_cast<void>(_driven->recompute());
    ASSERT_FALSE(driven->ExpressionEngine.isTouched());
    ASSERT_FALSE(_source->mustExecute());
    ASSERT_FALSE(_driven->mustExecute());
    expectPreparationRefusal();
    EXPECT_EQ(nativeInput->getValue(), source);
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));

    nativeInput->setValue(nullptr);
    static_cast<void>(_driven->recompute());
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    const auto result = apply(*operation);
    EXPECT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
}

TEST_F(DerivedExternalExpressionTest, cleanSourceWithDirtyAncestorIsRefused)
{
    auto* ancestor = _source->addObject<App::FeatureTestColumn>("Ancestor");
    ancestor->Column.setValue("C");
    source->setExpression(App::ObjectIdentifier(source->Column),
        std::shared_ptr<App::Expression>(App::Expression::parse(source, "Ancestor.Column")));
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());
    ancestor->Column.setValue("E");
    ASSERT_FALSE(source->isTouched());
    ASSERT_EQ(source->mustRecompute(), 0);
    ASSERT_TRUE(ancestor->isTouched());
    expectPreparationRefusal();
    // The compatibility preflight must also refuse this unsettled dependent.
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::ObjectModel;
    mutation.objectName = "Profile";
    mutation.stableObjectIdentity = _driven->collaborationObjectIdentity(*profile);
    const auto result = _driven->collaborationService().commitCompatibilityMutation(
        mutation, [&] { profile->Column.setValue("D"); });
    EXPECT_EQ(result.status, App::DocumentCommitStatus::Busy) << result.message;
    EXPECT_NE(result.message.find("document has pending recompute work outside the prepared operation"),
              std::string::npos) << result.message;
    EXPECT_EQ(profile->Column.getStrValue(), "A");
}

TEST_F(DerivedExternalExpressionTest, pendingForcedSourceRecomputeIsRefusedAtPreparation)
{
    auto pending = _source->recomputeAsync({source}, true, 0, App::RecomputeVenue::Isolated);
    ASSERT_TRUE(_source->recomputeCoordinator().hasPendingWork());
    ASSERT_FALSE(source->isTouched());
    ASSERT_EQ(source->mustRecompute(), 0);
    expectPreparationRefusal();
    static_cast<void>(pending->cancel());
}

TEST_F(DerivedExternalExpressionTest, pendingForcedSourceRecomputeIsRefusedAtEvaluation)
{
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    auto pending = _source->recomputeAsync({source}, true, 0, App::RecomputeVenue::Isolated);
    ASSERT_TRUE(_source->recomputeCoordinator().hasPendingWork());
    ASSERT_FALSE(source->isTouched());
    expectRefusal(apply(*operation));
    static_cast<void>(pending->cancel());
}

TEST_F(DerivedExternalExpressionTest, settledSourceMutationAfterPreparationIsRefused)
{
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    source->Column.setValue("E");
    static_cast<void>(_source->recompute());
    ASSERT_FALSE(source->isTouched());
    ASSERT_FALSE(_source->mustExecute());
    expectRefusal(apply(*operation));
}

TEST_F(DerivedExternalExpressionTest, ownerFallbackStillRefusesChangedExternalSource)
{
    auto* unopted = _driven->addObject("App::FeaturePython", "OwnerOnlyInput");
    ASSERT_FALSE(unopted->canRecomputeOnWorker());
    auto* link = dynamic_cast<App::PropertyLink*>(
        driven->addDynamicProperty("App::PropertyLink", "OwnerOnlyInput"));
    ASSERT_NE(link, nullptr);
    link->setValue(unopted);
    static_cast<void>(_driven->recompute());
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    source->Column.setValue("E");
    static_cast<void>(_source->recompute());
    expectRefusal(apply(*operation));
}

TEST_F(DerivedExternalExpressionTest, sourceCloseAfterPreparationIsRefused)
{
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    ASSERT_TRUE(App::GetApplication().closeDocument(_sourceName.c_str()));
    _source = nullptr;
    _sourceObject = nullptr;
    source = nullptr;
    expectRefusal(apply(*operation));
}

TEST_F(DerivedExternalExpressionTest, sourceReloadAfterPreparationIsRefused)
{
    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    _source->restore((_directory / "qa_hole.FCStd").string().c_str());
    static_cast<void>(_source->afterRestore());
    static_cast<void>(_source->recompute());
    ASSERT_FALSE(_source->mustExecute());
    expectRefusal(apply(*operation));
}

TEST_F(DerivedExternalExpressionTest, foreignThreadSourceReadIsRefused)
{
    // An unsupported caller must be refused before reading source objects,
    // even when both documents and all their properties are currently clean.
    std::thread foreign([&] {
        try {
            static_cast<void>(prepareOnCurrentThread());
            FAIL() << "accepted a foreign-thread source read";
        }
        catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find("unresolved cross-document dependency"),
                      std::string::npos) << error.what();
        }
    });
    foreign.join();
}

// clang-format on

TEST_F(DerivedExternalExpressionTest, sourceTransactionDefersPreparationUntilCommit)
{
    _source->openTransaction("Edit source");
    bool transactionOpen = true;
    const Base::ScopeGuard closeTransaction([&] {
        if (transactionOpen) {
            _source->abortTransaction();
        }
    });
    ASSERT_NE(_source->getBookedTransactionID(), 0);
    expectPreparationRefusal();
    _source->commitTransaction();
    transactionOpen = false;
    EXPECT_EQ(_source->getBookedTransactionID(), 0);

    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    const auto result = apply(*operation);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
}

TEST_F(DerivedExternalExpressionTest, fullReloadRestoresPreparationAfterPartialSourceLoad)
{
    ASSERT_NE(_source->addObject<App::FeatureTest>("Unrelated"), nullptr);
    static_cast<void>(_source->recompute());
    ASSERT_TRUE(_source->save());
    const auto sourcePath = (_directory / "qa_hole.FCStd").string();

    _source->restore(sourcePath.c_str(), false, {"Dims", "SourceColumn"});
    ASSERT_TRUE(_source->testStatus(App::Document::PartialDoc));
    ASSERT_NE(_source->getObject("SourceColumn"), nullptr);
    ASSERT_EQ(_source->getObject("Unrelated"), nullptr);
    expectPreparationRefusal();
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));

    _source->restore(sourcePath.c_str());
    ASSERT_FALSE(_source->testStatus(App::Document::PartialDoc));
    ASSERT_NE(_source->getObject("Unrelated"), nullptr);
    static_cast<void>(_source->recompute());
    static_cast<void>(_driven->recompute());

    auto preparation = prepare();
    ASSERT_TRUE(preparation.detachedTask);
    auto operation = preparation.detachedTask(std::stop_token {});
    const auto result = apply(*operation);
    ASSERT_TRUE(result.committed()) << result.message;
    EXPECT_EQ(driven->Value.getValue(), App::decodeColumn("C"));
}

// The registry visits expression containers through value snapshots. These tests
// drive every visiting site and use latches only; a broken lease hangs instead of
// passing by timing.
namespace
{
class HookedContainer final: public App::PropertyExpressionContainer
{
public:
    std::function<void()> onRelabel;
    std::function<void()> onRename;
    std::function<void()> onMove;
    std::function<void()> beforeWithdraw;
    std::function<void()> afterWithdraw;

    ~HookedContainer() override
    {
        if (beforeWithdraw) {
            beforeWithdraw();
        }
        withdrawExpressionContainer();
        if (afterWithdraw) {
            afterWithdraw();
        }
    }

    unsigned int getMemSize() const override { return 0; }
    App::Property* Copy() const override { return nullptr; }
    void Paste(const App::Property&) override {}
    void getLinksTo(std::vector<App::ObjectIdentifier>&, App::DocumentObject*, const char*,
                    bool) const override
    {}
    bool adjustLink(const std::set<App::DocumentObject*>&) override { return false; }
    App::Property* CopyOnLinkReplace(const App::DocumentObject*, App::DocumentObject*,
                                     App::DocumentObject*) const override
    {
        return nullptr;
    }
    std::map<App::ObjectIdentifier, const App::Expression*> getExpressions() const override
    {
        return {};
    }
    void setExpressions(std::map<App::ObjectIdentifier, App::ExpressionPtr>&&) override {}

protected:
    // The callback may destroy this object, so run a local copy.
    void onRelabeledDocument(const App::Document&) override { run(onRelabel); }
    void onRenameDynamicProperty(const App::Property&, const char*) override { run(onRename); }
    void onMoveDynamicProperty(const App::Property&, const App::DocumentObject&) override
    {
        run(onMove);
    }

private:
    static void run(const std::function<void()>& hook)
    {
        if (const auto local = hook) {
            local();
        }
    }
};

// An expression on a real object: its relabel callback runs from the engine of an
// attached owner, so the visit holds that owner while the hook runs.
class HoldingExpression final: public App::NumberExpression
{
public:
    HoldingExpression(const App::DocumentObject* owner, std::function<void()> hook)
        : App::NumberExpression(owner, Base::Quantity(1.0))
        , hook(std::move(hook))
    {}

protected:
    App::Expression* _copy() const override { return new HoldingExpression(getOwner(), {}); }

    bool _relabeledDocument(const std::string& oldName, const std::string& newName,
                            App::ExpressionVisitor& visitor) override
    {
        if (hook) {
            hook();
        }
        return App::NumberExpression::_relabeledDocument(oldName, newName, visitor);
    }

private:
    std::function<void()> hook;
};

enum class Site { Relabel, Rename, Move, Undo };
}  // namespace

class ExpressionRegistryTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        name = App::GetApplication().getUniqueDocumentName("registry");
        doc = App::GetApplication().newDocument(name.c_str(), "testUser");
        object = doc->addObject("App::FeatureTest");
        property = object->addDynamicProperty("App::PropertyString", "Moved");
        doc->Label.setValue("registry-relabelled");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(name.c_str());
    }

    void hook(HookedContainer& container, Site site, std::function<void()> fn)
    {
        (site == Site::Relabel ? container.onRelabel
         : site == Site::Rename ? container.onRename
                                : container.onMove) = std::move(fn);
    }

    void fire(Site site)
    {
        auto& application = App::GetApplication();
        switch (site) {
            case Site::Relabel:
                application.signalRelabelDocument(*doc);
                break;
            case Site::Rename:
                application.signalRenameDynamicProperty(*property, "Old");
                break;
            case Site::Move:
                application.signalMoveDynamicProperty(*property, *object);
                break;
            case Site::Undo:
                application.signalUndoDocument(*doc);
                break;
        }
    }

    std::string name;
    App::Document* doc = nullptr;
    App::DocumentObject* object = nullptr;
    App::Property* property = nullptr;
};

class ExpressionRegistrySiteTest: public ExpressionRegistryTest,
                                  public ::testing::WithParamInterface<Site>
{};

INSTANTIATE_TEST_SUITE_P(Sites, ExpressionRegistrySiteTest,
                         ::testing::Values(Site::Relabel, Site::Rename, Site::Move));

TEST_P(ExpressionRegistrySiteTest, everySiteVisitsEveryRegisteredContainerOnce)
{
    int calls = 0;
    std::array<std::unique_ptr<HookedContainer>, 3> containers;
    for (auto& container : containers) {
        container = std::make_unique<HookedContainer>();
        hook(*container, GetParam(), [&] { ++calls; });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 3);
}

TEST_P(ExpressionRegistrySiteTest, containerDestroyedByAnEarlierCallbackIsSkipped)
{
    int calls = 0;
    std::array<std::unique_ptr<HookedContainer>, 3> containers;
    for (auto& container : containers) {
        container = std::make_unique<HookedContainer>();
        hook(*container, GetParam(), [&] {
            ++calls;
            for (auto& other : containers) {
                other.reset();  // the one running is destroyed too
            }
        });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 1);
}

TEST_P(ExpressionRegistrySiteTest, containerDestroyingItselfLetsTheVisitContinue)
{
    int calls = 0;
    std::array<std::unique_ptr<HookedContainer>, 3> containers;
    for (std::size_t i = 0; i < containers.size(); ++i) {
        containers[i] = std::make_unique<HookedContainer>();
        hook(*containers[i], GetParam(), [&, i] {
            ++calls;
            containers[i].reset();
        });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 3);
}

TEST_P(ExpressionRegistrySiteTest, containerCreatedDuringTheVisitIsNotVisited)
{
    int calls = 0;
    int lateCalls = 0;
    std::unique_ptr<HookedContainer> late;
    std::array<std::unique_ptr<HookedContainer>, 2> containers;
    for (auto& container : containers) {
        container = std::make_unique<HookedContainer>();
        hook(*container, GetParam(), [&] {
            ++calls;
            if (!late) {
                late = std::make_unique<HookedContainer>();
                hook(*late, GetParam(), [&] { ++lateCalls; });
            }
        });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(lateCalls, 0);
}

TEST_P(ExpressionRegistrySiteTest, reusedAddressIsNotTheEntryThatWasSnapshotted)
{
    // Two slots; a callback replaces the other one in place at the same address.
    alignas(HookedContainer) std::array<std::byte, 2 * sizeof(HookedContainer)> raw;
    std::array<HookedContainer*, 2> slots {};
    int oldCalls = 0;
    int replacementCalls = 0;
    bool replaced = false;
    std::function<void(std::size_t, bool)> create = [&](std::size_t i, bool replacement) {
        slots[i] = new (raw.data() + i * sizeof(HookedContainer)) HookedContainer;
        hook(*slots[i], GetParam(), [&, i, replacement] {
            if (replacement) {
                ++replacementCalls;
                return;
            }
            ++oldCalls;
            if (!replaced) {
                replaced = true;
                const auto other = 1 - i;
                slots[other]->~HookedContainer();
                create(other, true);
            }
        });
    };
    create(0, false);
    create(1, false);
    fire(GetParam());
    slots[0]->~HookedContainer();
    slots[1]->~HookedContainer();
    EXPECT_EQ(oldCalls, 1);
    EXPECT_EQ(replacementCalls, 0);
}

TEST_P(ExpressionRegistrySiteTest, anotherThreadMayCreateAndDestroyDuringAHeldVisit)
{
    int calls = 0;
    int extraCalls = 0;
    std::array<std::unique_ptr<HookedContainer>, 2> containers;
    for (auto& container : containers) {
        container = std::make_unique<HookedContainer>();
        hook(*container, GetParam(), [&] {
            ++calls;
            // The visit is held here. Registering and withdrawing on another
            // thread must neither block on it nor be visited by it.
            std::thread other([&] {
                HookedContainer extra;
                hook(extra, GetParam(), [&] { ++extraCalls; });
            });
            other.join();
        });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(extraCalls, 0);
}

TEST_P(ExpressionRegistrySiteTest, destroyingAnUnvisitedContainerOnAnotherThreadSkipsIt)
{
    int calls = 0;
    std::array<std::unique_ptr<HookedContainer>, 2> containers;
    std::array<bool, 2> visited {};
    for (std::size_t i = 0; i < containers.size(); ++i) {
        containers[i] = std::make_unique<HookedContainer>();
        hook(*containers[i], GetParam(), [&, i] {
            ++calls;
            visited[i] = true;
            // Join before returning: the visit is held here and the other thread
            // neither blocks on it nor is blocked by it.
            std::thread other([&, i] { containers[1 - i].reset(); });
            other.join();
        });
    }
    fire(GetParam());
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(std::count(visited.begin(), visited.end(), true), 1);
}

TEST_P(ExpressionRegistrySiteTest, callbackExceptionTravelsAndLaterVisitsStillWork)
{
    HookedContainer thrower;
    hook(thrower, GetParam(), [] { throw Base::RuntimeError("callback failed"); });
    EXPECT_ANY_THROW(fire(GetParam()));
    int calls = 0;
    hook(thrower, GetParam(), [&] { ++calls; });
    fire(GetParam());
    EXPECT_EQ(calls, 1);
}

TEST_F(ExpressionRegistryTest, undoSiteSkipsContainersWithoutAnAttachedOwner)
{
    // A bare container has no owner: the undo visit reaches it but leaves it alone.
    HookedContainer bare;
    EXPECT_NO_THROW(fire(Site::Undo));
}

// The visit holds an attached owner while its callback runs.
namespace
{
void holdOnRelabel(App::DocumentObject& object, std::function<void()> hook)
{
    object.setExpression(App::ObjectIdentifier::parse(&object, "Float"),
                         std::make_shared<HoldingExpression>(&object, std::move(hook)));
}
}  // namespace

TEST_F(ExpressionRegistryTest, ownerCannotBeRemovedOnAnotherThreadDuringItsCallback)
{
    const std::string objectName = object->getNameInDocument();
    std::string refusal;
    int calls = 0;
    holdOnRelabel(*object, [&] {
        ++calls;
        std::thread other([&] {
            try {
                doc->removeObject(objectName.c_str());
            }
            catch (const Base::Exception& e) {
                refusal = e.what();
            }
        });
        other.join();
        EXPECT_NE(doc->getObject(objectName.c_str()), nullptr);
    });
    fire(Site::Relabel);
    EXPECT_EQ(calls, 1);
    EXPECT_NE(refusal.find("in use by an external link"), std::string::npos) << refusal;
    EXPECT_NO_THROW(doc->removeObject(objectName.c_str()));
    EXPECT_EQ(doc->getObject(objectName.c_str()), nullptr);
}

TEST_F(ExpressionRegistryTest, closingTheOwnerDocumentWaitsForTheCallback)
{
    // The hook runs on the closing thread, before it waits for admitted calls.
    struct Closing
    {
        std::shared_ptr<App::Internal::CollaborationServiceLifetimeGate> gate;
        std::thread::id visitor;
        bool visitorAdmitted = false;
        std::promise<void> reached;
    };
    static Closing* closing;
    Closing state;
    state.gate = App::Internal::recomputeObjectAttachment(object)->lifetimeGate.lock();
    state.visitor = std::this_thread::get_id();
    ASSERT_NE(state.gate, nullptr);
    closing = &state;
    App::Internal::setPostMarkClosingHookForTesting([] {
        {
            std::lock_guard lock(closing->gate->mutex);
            closing->visitorAdmitted = closing->gate->accessOwners.contains(closing->visitor);
        }
        closing->reached.set_value();
    });
    const auto resetHook = qScopeGuard([] {
        App::Internal::setPostMarkClosingHookForTesting(nullptr);
        closing = nullptr;
    });

    std::atomic<bool> callbackDone {false};
    bool doneWhenCloseReturned = false;
    std::thread other;
    holdOnRelabel(*object, [&] {
        other = std::thread([&] {
            App::GetApplication().closeDocument(name.c_str());
            doneWhenCloseReturned = callbackDone.load();
        });
        state.reached.get_future().wait();
        callbackDone = true;
    });
    fire(Site::Relabel);
    ASSERT_TRUE(other.joinable());
    other.join();
    EXPECT_TRUE(state.visitorAdmitted);
    EXPECT_TRUE(doneWhenCloseReturned);
}

TEST_F(ExpressionRegistryTest, ownerInRemovalIsSkippedAndOthersAreStillVisited)
{
    int ownerCalls = 0;
    int bareCalls = 0;
    int visitsInRemoval = 0;
    HookedContainer bare;
    bare.onRelabel = [&] { ++bareCalls; };
    holdOnRelabel(*object, [&] { ++ownerCalls; });
    // The deleted-object signal runs while the removal has begun.
    fastsignals::scoped_connection connection = doc->signalDeletedObject.connect(
        [&](const App::DocumentObject&) {
            const int before = ownerCalls;
            fire(Site::Relabel);
            visitsInRemoval = ownerCalls - before;
        });
    doc->removeObject(object->getNameInDocument());
    EXPECT_EQ(visitsInRemoval, 0);
    EXPECT_EQ(ownerCalls, 0);
    EXPECT_EQ(bareCalls, 1);
}

TEST_F(ExpressionRegistryTest, throwingCallbackReleasesTheOwner)
{
    const std::string objectName = object->getNameInDocument();
    holdOnRelabel(*object, [] { throw Base::RuntimeError("callback failed"); });
    EXPECT_ANY_THROW(fire(Site::Relabel));
    EXPECT_NO_THROW(doc->removeObject(objectName.c_str()));
    EXPECT_EQ(doc->getObject(objectName.c_str()), nullptr);
}

TEST_F(ExpressionRegistryTest, nestedVisitsHoldTheOwnerOnceEach)
{
    const std::string objectName = object->getNameInDocument();
    int depth = 0;
    int innerCalls = 0;
    holdOnRelabel(*object, [&] {
        if (depth++ == 0) {
            fire(Site::Relabel);
        }
        else {
            ++innerCalls;
        }
    });
    fire(Site::Relabel);
    EXPECT_EQ(innerCalls, 1);
    EXPECT_NO_THROW(doc->removeObject(objectName.c_str()));
    EXPECT_EQ(doc->getObject(objectName.c_str()), nullptr);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace
{
// Lets a held visit continue as soon as the withdrawal either starts to wait
// or has finished, so a missing wait fails at once and nothing depends on speed.
struct WithdrawProbe
{
    std::promise<void> proceed;
    std::atomic<bool> signalled {false};
    std::atomic<bool> waited {false};
    std::atomic<bool> visitEnded {false};
    std::atomic<bool> withdrawnAfterVisit {false};

    void signal()
    {
        if (!signalled.exchange(true)) {
            proceed.set_value();
        }
    }
};
struct WithdrawOutcome
{
    bool waited;
    bool withdrawnAfterVisit;
};
WithdrawProbe* activeProbe = nullptr;

void clearWithdrawProbe()
{
    App::registerExpressionContainerWithdrawWaitHook(nullptr);
    activeProbe = nullptr;
}
}  // namespace

// Holds a visit of `container` inside its relabel callback (after `during` ran),
// withdraws it on another thread and reports whether that withdrawal waited.
static WithdrawOutcome withdrawalWaitsForHeldVisit(
    std::function<void(HookedContainer&)> prepare,
    std::function<void(HookedContainer&)> during,
    const std::function<void()>& fireVisit)
{
    WithdrawProbe probe;
    activeProbe = &probe;
    App::registerExpressionContainerWithdrawWaitHook([] {
        activeProbe->waited = true;
        activeProbe->signal();
    });
    const auto cleanup = qScopeGuard(clearWithdrawProbe);
    std::promise<void> held;
    auto* container = new HookedContainer;
    prepare(*container);
    container->afterWithdraw = [&] {
        probe.withdrawnAfterVisit = probe.visitEnded.load();
        probe.signal();
    };
    container->onRelabel = [&] {
        during(*container);
        held.set_value();
        probe.proceed.get_future().wait();
        probe.visitEnded = true;
    };
    std::thread visitor([&] { fireVisit(); });
    held.get_future().wait();
    std::thread remover([&] { delete container; });
    remover.join();
    visitor.join();
    return {probe.waited.load(), probe.withdrawnAfterVisit.load()};
}

TEST_F(ExpressionRegistryTest, detachedWithdrawalWaitsForAVisitOnAnotherThread)
{
    const auto outcome = withdrawalWaitsForHeldVisit(
        [](HookedContainer& c) { App::markExpressionContainerSnapshotForTest(c); },
        [](HookedContainer&) {},
        [&] { fire(Site::Relabel); });
    EXPECT_TRUE(outcome.waited);
    EXPECT_TRUE(outcome.withdrawnAfterVisit);
}

TEST_F(ExpressionRegistryTest, nestedVisitOnTheSameThreadKeepsTheOuterLease)
{
    // The inner visit of the same copy ends first. It must not release the outer one.
    const auto outcome = withdrawalWaitsForHeldVisit(
        [&](HookedContainer& c) {
            App::markExpressionContainerSnapshotForTest(c);
            c.onRename = [] {};
        },
        [&](HookedContainer&) { fire(Site::Rename); },
        [&] { fire(Site::Relabel); });
    EXPECT_TRUE(outcome.waited);
    EXPECT_TRUE(outcome.withdrawnAfterVisit);
}

TEST_F(ExpressionRegistryTest, copyMarkedDuringAVisitIsWaitedFor)
{
    // The visit started before the copy was marked.
    const auto outcome = withdrawalWaitsForHeldVisit(
        [](HookedContainer&) {},
        [](HookedContainer& c) { App::markExpressionContainerSnapshotForTest(c); },
        [&] { fire(Site::Relabel); });
    EXPECT_TRUE(outcome.waited);
    EXPECT_TRUE(outcome.withdrawnAfterVisit);
}

TEST_F(ExpressionRegistryTest, unmarkedWithdrawalWaitsForAnUnpinnedVisit)
{
    const auto outcome = withdrawalWaitsForHeldVisit(
        [](HookedContainer&) {},
        [](HookedContainer&) {},
        [&] { fire(Site::Relabel); });
    EXPECT_TRUE(outcome.waited);
    EXPECT_TRUE(outcome.withdrawnAfterVisit);
}

TEST_F(ExpressionRegistryTest, detachedContainerMayWithdrawFromInsideItsOwnVisit)
{
    int calls = 0;
    auto* detached = new HookedContainer;
    App::markExpressionContainerSnapshotForTest(*detached);
    detached->onRelabel = [&] {
        ++calls;
        delete detached;
    };
    fire(Site::Relabel);
    EXPECT_EQ(calls, 1);
}

TEST_F(ExpressionRegistryTest, detachedWithdrawalAfterAThrowingVisitDoesNotWait)
{
    auto* detached = new HookedContainer;
    App::markExpressionContainerSnapshotForTest(*detached);
    detached->onRelabel = [] { throw Base::RuntimeError("callback failed"); };
    EXPECT_ANY_THROW(fire(Site::Relabel));
    delete detached;
}

namespace
{
struct RemovedOwnerProbe
{
    std::mutex mutex;
    std::condition_variable changed;
    bool visitEntered = false;
    bool releaseVisit = false;
    bool expressionDestroyed = false;
    bool withdrawalWaiting = false;
    bool destroyedBeforeWithdrawal = false;
    bool ownerUsable = false;
    bool purgeFinished = false;
};

class RemovedOwnerExpression final: public App::NumberExpression
{
public:
    RemovedOwnerExpression(const App::DocumentObject* owner,
                           std::shared_ptr<RemovedOwnerProbe> probe,
                           std::function<void()> whileBlocked)
        : App::NumberExpression(owner, Base::Quantity(1.0))
        , probe(std::move(probe))
        , whileBlocked(std::move(whileBlocked))
    {}

    ~RemovedOwnerExpression() override
    {
        auto local = probe;
        if (blocked.load()) {
            std::lock_guard lock(local->mutex);
            local->expressionDestroyed = true;
            local->changed.notify_all();
        }
    }

protected:
    App::Expression* _copy() const override
    {
        return new RemovedOwnerExpression(getOwner(), probe, whileBlocked);
    }

    bool _relabeledDocument(const std::string&, const std::string&,
                            App::ExpressionVisitor&) override
    {
        auto local = probe;
        auto callback = whileBlocked;
        std::unique_lock lock(local->mutex);
        blocked = true;
        local->visitEntered = true;
        local->changed.notify_all();
        local->changed.wait(lock, [&] { return local->releaseVisit; });
        const bool destroyed = local->expressionDestroyed;
        lock.unlock();
        if (destroyed) {
            throw Base::RuntimeError("owner destroyed during visit");
        }
        if (callback) {
            callback();
        }
        return false;
    }

private:
    std::shared_ptr<RemovedOwnerProbe> probe;
    std::function<void()> whileBlocked;
    std::atomic<bool> blocked {false};
};

std::atomic<RemovedOwnerProbe*> activeRemovedOwnerProbe {nullptr};
std::atomic<int> removedOwnerHookCalls {0};

void countRemovedOwnerWithdrawHook()
{
    ++removedOwnerHookCalls;
}

void removedOwnerWithdrawHook()
{
    auto* probe = activeRemovedOwnerProbe.load(std::memory_order_acquire);
    if (!probe) {
        return;
    }
    std::lock_guard lock(probe->mutex);
    probe->withdrawalWaiting = true;
    probe->destroyedBeforeWithdrawal = probe->expressionDestroyed;
    probe->changed.notify_all();
}

struct StopOwnerVisit
{};
}  // namespace

TEST_F(ExpressionRegistryTest, removedOwnerWaitsForCallbackBeforeHistoryPurge)
{
    auto* removed = doc->addObject("App::FeatureTest", "RemovedExpressionOwner");
    const std::string removedName = removed->getNameInDocument();
    const auto probe = std::make_shared<RemovedOwnerProbe>();
    bool ownerUsable = false;
    removed->setExpression(
        App::ObjectIdentifier::parse(removed, "Float"),
        std::make_shared<RemovedOwnerExpression>(removed, probe, [&] {
            ownerUsable = removed->getPropertyByName("Float") != nullptr
                && !removed->ExpressionEngine.getExpressions().empty();
            std::lock_guard lock(probe->mutex);
            probe->ownerUsable = ownerUsable;
            probe->changed.notify_all();
        })
    );
    doc->openTransaction("remove expression owner");
    doc->removeObject(removedName.c_str());
    doc->commitTransaction();

    activeRemovedOwnerProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(removedOwnerWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeRemovedOwnerProbe.store(nullptr, std::memory_order_release);
    });

    std::string visitError;
    std::thread visitor([&] {
        try {
            App::GetApplication().signalRelabelDocument(*doc);
        }
        catch (const Base::Exception& e) {
            visitError = e.what();
        }
        catch (...) {
            visitError = "unknown exception";
        }
    });
    bool entered = false;
    {
        std::unique_lock lock(probe->mutex);
        entered = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->visitEntered;
        });
        if (!entered) {
            probe->releaseVisit = true;
            probe->changed.notify_all();
        }
    }
    if (!entered) {
        visitor.join();
        FAIL() << "visit did not enter";
    }

    std::thread remover([&] {
        doc->clearUndos();
        std::lock_guard lock(probe->mutex);
        probe->purgeFinished = true;
        probe->changed.notify_all();
    });
    bool observed = false;
    bool waited = false;
    bool finishedBeforeRelease = false;
    {
        std::unique_lock lock(probe->mutex);
        observed = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->withdrawalWaiting || probe->purgeFinished;
        });
        waited = probe->withdrawalWaiting;
        finishedBeforeRelease = probe->purgeFinished;
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(observed);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(finishedBeforeRelease);
    EXPECT_FALSE(probe->destroyedBeforeWithdrawal);
    EXPECT_TRUE(probe->ownerUsable);
    EXPECT_TRUE(ownerUsable);
    EXPECT_TRUE(visitError.empty()) << visitError;
}

namespace
{
// Makes the test thread the GUI thread. A blocking task from another thread
// waits until the GUI thread serves it; its deadline is only the failure limit.
class MarshalledTaskGui final
{
public:
    MarshalledTaskGui()
        : mainThread(std::this_thread::get_id())
    {
        active.store(this, std::memory_order_release);
        previous = App::Test::exchangeMainThreadSignalHooks({&isMain, &invoke, &service});
    }

    ~MarshalledTaskGui()
    {
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(previous));
        active.store(nullptr, std::memory_order_release);
    }

    MarshalledTaskGui(const MarshalledTaskGui&) = delete;
    MarshalledTaskGui& operator=(const MarshalledTaskGui&) = delete;

    bool waitForQueuedTask(const std::chrono::milliseconds limit)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, limit, [&] { return queued > 0; });
    }

    bool timedOut()
    {
        std::lock_guard lock(mutex);
        return expired;
    }

private:
    struct Task
    {
        std::function<void()> fn;
        bool blocking = false;
        bool done = false;
    };

    static bool isMain()
    {
        auto* gui = active.load(std::memory_order_acquire);
        return !gui || std::this_thread::get_id() == gui->mainThread;
    }

    static void invoke(std::function<void()>&& fn, const bool blocking)
    {
        auto* gui = active.load(std::memory_order_acquire);
        if (!gui || std::this_thread::get_id() == gui->mainThread) {
            fn();
            return;
        }
        gui->post(std::move(fn), blocking);
    }

    static void service(const std::chrono::milliseconds maxWait)
    {
        auto* gui = active.load(std::memory_order_acquire);
        if (gui && std::this_thread::get_id() == gui->mainThread) {
            gui->serve(maxWait);
        }
    }

    void post(std::function<void()>&& fn, const bool blocking)
    {
        auto task = std::make_shared<Task>();
        task->fn = std::move(fn);
        task->blocking = blocking;
        std::unique_lock lock(mutex);
        if (expired) {
            return;  // The GUI thread stopped serving: drop later tasks too.
        }
        tasks.push_back(task);
        ++queued;
        changed.notify_all();
        if (blocking
            && !changed.wait_for(lock, tests::scaledTimeout(std::chrono::seconds(20)), [&] {
                   return task->done;
               })) {
            expired = true;
            tasks.clear();
        }
    }

    void serve(const std::chrono::milliseconds maxWait)
    {
        std::deque<std::shared_ptr<Task>> batch;
        {
            std::unique_lock lock(mutex);
            changed.wait_for(lock, maxWait, [&] { return !tasks.empty(); });
            batch.swap(tasks);
        }
        for (const auto& task : batch) {
            {
                std::optional<App::MainThreadSignalConfig::BlockingInvokeScope> scope;
                if (task->blocking) {
                    scope.emplace();
                }
                task->fn();
            }
            std::lock_guard lock(mutex);
            task->done = true;
            changed.notify_all();
        }
    }

    static inline std::atomic<MarshalledTaskGui*> active {nullptr};
    const std::thread::id mainThread;
    App::Test::MainThreadSignalHooks previous {};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::shared_ptr<Task>> tasks;
    int queued = 0;
    bool expired = false;
};
}  // namespace

TEST_F(ExpressionRegistryTest, historyPurgeServesTheGuiTaskOfARenameOnARemovedOwner)
{
    // A worker renames a property that a removed object's expression uses. The
    // rename marshals signalBeforeChangeObject to the GUI thread while that
    // thread purges the history and waits for the visit to end.
    ASSERT_NE(object->addDynamicProperty("App::PropertyFloat", "Source"), nullptr);
    auto* renamed = object->addDynamicProperty("App::PropertyFloat", "Renamed");
    ASSERT_NE(renamed, nullptr);
    auto* removed = doc->addObject("App::FeatureTest", "RenamedSourceUser");
    const std::string removedName = removed->getNameInDocument();
    const App::Property* engine = &removed->ExpressionEngine;
    removed->setExpression(
        App::ObjectIdentifier::parse(removed, "Float"),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            removed, std::string(object->getNameInDocument()) + ".Source")));
    doc->openTransaction("remove expression user");
    doc->removeObject(removedName.c_str());
    doc->commitTransaction();
    // The history purge withdraws the removed owner's detached snapshot.
    App::markExpressionContainerSnapshotForTest(removed->ExpressionEngine);

    // Only the GUI thread runs this slot.
    const auto guiThread = std::this_thread::get_id();
    bool servedOnGui = false;
    fastsignals::scoped_connection watch = doc->signalBeforeChangeObject.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            servedOnGui |= &property == engine && std::this_thread::get_id() == guiThread;
        });

    MarshalledTaskGui gui;
    std::string renameError;
    std::thread worker([&] {
        try {
            App::GetApplication().signalRenameDynamicProperty(*renamed, "Source");
        }
        catch (const Base::Exception& e) {
            renameError = e.what();
        }
        catch (...) {
            renameError = "unknown exception";
        }
    });
    const bool queued = gui.waitForQueuedTask(tests::scaledTimeout(std::chrono::seconds(30)));
    if (queued) {
        doc->clearUndos();
    }
    worker.join();

    ASSERT_TRUE(queued) << "the rename marshalled no task: " << renameError;
    EXPECT_FALSE(gui.timedOut()) << "the history purge did not serve the rename's GUI task";
    EXPECT_TRUE(servedOnGui);
    EXPECT_TRUE(renameError.empty()) << renameError;

    // A withdrawal on a non-GUI thread still waits for its release event.
    const auto outcome = withdrawalWaitsForHeldVisit(
        [](HookedContainer& container) {
            App::markExpressionContainerSnapshotForTest(container);
        },
        [](HookedContainer&) {},
        [&] { fire(Site::Relabel); });
    EXPECT_TRUE(outcome.waited);
    EXPECT_TRUE(outcome.withdrawnAfterVisit);
}

TEST_F(ExpressionRegistryTest, clearingHistoryInsideARemovedOwnersCallbackDoesNotWait)
{
    auto* removed = doc->addObject("App::FeatureTest", "RemovedSelfPurgeOwner");
    const std::string removedName = removed->getNameInDocument();
    const auto probe = std::make_shared<RemovedOwnerProbe>();
    bool cleared = false;
    removed->setExpression(
        App::ObjectIdentifier::parse(removed, "Float"),
        std::make_shared<RemovedOwnerExpression>(removed, probe, [&] {
            doc->clearUndos();
            cleared = true;
            throw StopOwnerVisit {};
        })
    );
    doc->openTransaction("remove expression owner");
    doc->removeObject(removedName.c_str());
    doc->commitTransaction();

    removedOwnerHookCalls = 0;
    App::registerExpressionContainerWithdrawWaitHook(countRemovedOwnerWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
    });
    {
        std::lock_guard lock(probe->mutex);
        probe->releaseVisit = true;
    }

    bool caught = false;
    try {
        App::GetApplication().signalRelabelDocument(*doc);
    }
    catch (const StopOwnerVisit&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    EXPECT_TRUE(cleared);
    EXPECT_EQ(removedOwnerHookCalls.load(), 0);
}

TEST_F(ExpressionRegistryTest, throwingCallbackReleasesRemovedOwnerBeforePurge)
{
    auto* removed = doc->addObject("App::FeatureTest", "RemovedThrowingOwner");
    const std::string removedName = removed->getNameInDocument();
    holdOnRelabel(*removed, [] { throw Base::RuntimeError("callback failed"); });
    doc->openTransaction("remove expression owner");
    doc->removeObject(removedName.c_str());
    doc->commitTransaction();

    EXPECT_ANY_THROW(App::GetApplication().signalRelabelDocument(*doc));
    removedOwnerHookCalls = 0;
    App::registerExpressionContainerWithdrawWaitHook(countRemovedOwnerWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
    });
    EXPECT_NO_THROW(doc->clearUndos());
    EXPECT_EQ(removedOwnerHookCalls.load(), 0);
}

TEST_F(ExpressionRegistryTest, removedOwnerContainersAreNotVisitedAfterPurge)
{
    class OwnerWithExternalContainer final: public App::DocumentObject
    {
    public:
        App::PropertyExpressionContainer* extra = nullptr;

        void visitProperties(const std::function<void(App::Property*)>& visitor) const override
        {
            App::DocumentObject::visitProperties(visitor);
            if (extra) {
                visitor(extra);
            }
        }
    };

    auto owned = std::make_unique<OwnerWithExternalContainer>();
    auto* removed = owned.get();
    ASSERT_TRUE(doc->addObject(removed, "RemovedPurgeOwner"));
    owned.release();
    const std::string removedName = removed->getNameInDocument();
    auto orphan = std::make_unique<HookedContainer>();
    orphan->setContainer(removed);
    removed->extra = orphan.get();
    doc->openTransaction("remove owner");
    doc->removeObject(removedName.c_str());
    doc->commitTransaction();
    doc->clearUndos();

    int calls = 0;
    orphan->onRelabel = [&] { ++calls; };
    fire(Site::Relabel);
    EXPECT_EQ(calls, 0);
    orphan->setContainer(nullptr);
    orphan.reset();
}

namespace
{
struct TeardownWaitProbe
{
    std::mutex mutex;
    std::condition_variable changed;
    bool armedTrigger = false;
    bool armedVisit = false;
    bool triggerReached = false;
    bool detachedBeforeVisit = false;
    bool visitEntered = false;
    bool releaseVisit = false;
    bool destructorStarted = false;
    bool expressionDestroyed = false;
    bool withdrawalWaiting = false;
    bool destructorStartedBeforeWithdrawal = false;
    bool destroyedBeforeWithdrawal = false;
    bool teardownFinished = false;
    bool triggerOnce(const App::DocumentObject* target)
    {
        std::unique_lock lock(mutex);
        if (!armedTrigger || triggered) {
            return false;
        }
        triggered = true;
        detachedBeforeVisit =
            target && !App::Internal::recomputeObjectAttachment(target).has_value();
        triggerReached = true;
        changed.notify_all();
        changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return visitEntered || releaseVisit; }
        );
        return true;
    }

    bool triggered = false;
};

class BlockingTeardownExpression final: public App::NumberExpression
{
public:
    BlockingTeardownExpression(const App::DocumentObject* owner,
                               std::shared_ptr<TeardownWaitProbe> probe)
        : App::NumberExpression(owner, Base::Quantity(1.0))
        , probe(std::move(probe))
    {}

    ~BlockingTeardownExpression() override
    {
        auto local = probe;
        std::lock_guard lock(local->mutex);
        if (blocked) {
            local->expressionDestroyed = true;
            local->changed.notify_all();
        }
    }

protected:
    App::Expression* _copy() const override
    {
        return new BlockingTeardownExpression(getOwner(), probe);
    }

    bool _relabeledDocument(const std::string& oldName,
                            const std::string& newName,
                            App::ExpressionVisitor& visitor) override
    {
        auto local = probe;
        std::unique_lock lock(local->mutex);
        if (!local->armedVisit) {
            lock.unlock();
            return App::NumberExpression::_relabeledDocument(oldName, newName, visitor);
        }
        blocked = true;
        local->visitEntered = true;
        local->changed.notify_all();
        local->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return local->releaseVisit; }
        );
        const bool destroyed = local->expressionDestroyed;
        lock.unlock();
        if (destroyed) {
            throw Base::RuntimeError("owner destroyed during unpinned visit");
        }
        return false;
    }

private:
    std::shared_ptr<TeardownWaitProbe> probe;
    bool blocked = false;
};

class DestructorTrackerObject final: public App::DocumentObject
{
public:
    explicit DestructorTrackerObject(std::shared_ptr<TeardownWaitProbe> probe,
                                     bool triggerOnDestroy = false)
        : probe(std::move(probe))
        , triggerOnDestroy(triggerOnDestroy)
    {}

    ~DestructorTrackerObject() override
    {
        {
            std::lock_guard lock(probe->mutex);
            probe->destructorStarted = true;
            probe->changed.notify_all();
        }
        if (triggerOnDestroy) {
            probe->triggerOnce(this);
        }
    }

private:
    std::shared_ptr<TeardownWaitProbe> probe;
    bool triggerOnDestroy = false;
};

class CloseTriggerObject final: public App::DocumentObject
{
public:
    CloseTriggerObject(const App::DocumentObject* target,
                       std::shared_ptr<TeardownWaitProbe> probe)
        : target(target)
        , probe(std::move(probe))
    {}

    void visitProperties(const std::function<void(App::Property*)>& visitor) const override
    {
        App::DocumentObject::visitProperties(visitor);
        if (target && !App::Internal::recomputeObjectAttachment(target).has_value()) {
            probe->triggerOnce(target);
        }
    }

private:
    const App::DocumentObject* target;
    std::shared_ptr<TeardownWaitProbe> probe;
};

class CopyDestroyTriggerExpression final: public App::NumberExpression
{
public:
    CopyDestroyTriggerExpression(const App::DocumentObject* owner,
                                 const App::DocumentObject* target,
                                 std::shared_ptr<TeardownWaitProbe> probe,
                                 bool isCopy)
        : App::NumberExpression(owner, Base::Quantity(2.0))
        , target(target)
        , probe(std::move(probe))
        , isCopy(isCopy)
    {}

    ~CopyDestroyTriggerExpression() override
    {
        if (!isCopy) {
            return;
        }
        std::unique_lock lock(probe->mutex);
        if (!probe->armedTrigger) {
            return;
        }
        probe->detachedBeforeVisit =
            target && !App::Internal::recomputeObjectAttachment(target).has_value();
        probe->triggerReached = true;
        probe->changed.notify_all();
        probe->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return probe->visitEntered || probe->releaseVisit; }
        );
    }

protected:
    App::Expression* _copy() const override
    {
        return new CopyDestroyTriggerExpression(getOwner(), target, probe, true);
    }

private:
    const App::DocumentObject* target;
    std::shared_ptr<TeardownWaitProbe> probe;
    bool isCopy = false;
};

std::atomic<TeardownWaitProbe*> activeTeardownWaitProbe {nullptr};

void teardownWaitWithdrawHook()
{
    auto* probe = activeTeardownWaitProbe.load(std::memory_order_acquire);
    if (!probe) {
        return;
    }
    std::lock_guard lock(probe->mutex);
    probe->withdrawalWaiting = true;
    probe->destructorStartedBeforeWithdrawal = probe->destructorStarted;
    probe->destroyedBeforeWithdrawal = probe->expressionDestroyed;
    probe->changed.notify_all();
}
}  // namespace

TEST_F(ExpressionRegistryTest, closeDocumentWaitsForUnpinnedVisitAfterDetach)
{
    auto& application = App::GetApplication();
    const std::string otherName = application.getUniqueDocumentName("registry-close-relabel");
    auto* otherDoc = application.newDocument(otherName.c_str(), "testUser");
    ASSERT_NE(otherDoc, nullptr);
    const auto closeOther = qScopeGuard([&] { application.closeDocument(otherName.c_str()); });
    otherDoc->Label.setValue("registry-close-relabel-updated");

    const auto probe = std::make_shared<TeardownWaitProbe>();
    auto ownedTarget = std::make_unique<DestructorTrackerObject>(probe, true);
    auto* targetObj = ownedTarget.get();
    auto ownedTrigger = std::make_unique<CloseTriggerObject>(targetObj, probe);
    auto* triggerObj = ownedTrigger.get();
    // Added in both insertion and name order so A_Trigger runs before B_Target
    // in both clearObjectDependenciesForDocumentTeardown and clearDocument.
    ASSERT_TRUE(doc->addObject(triggerObj, "A_Trigger"));
    ownedTrigger.release();
    ASSERT_TRUE(doc->addObject(targetObj, "B_Target"));
    ownedTarget.release();
    ASSERT_NE(targetObj->addDynamicProperty("App::PropertyFloat", "Float"), nullptr);
    targetObj->setExpression(
        App::ObjectIdentifier::parse(targetObj, "Float"),
        std::make_shared<BlockingTeardownExpression>(targetObj, probe)
    );

    activeTeardownWaitProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(teardownWaitWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeTeardownWaitProbe.store(nullptr, std::memory_order_release);
    });

    {
        std::lock_guard lock(probe->mutex);
        probe->armedTrigger = true;
    }

    std::thread remover([&] {
        application.closeDocument(name.c_str());
        std::lock_guard lock(probe->mutex);
        probe->teardownFinished = true;
        probe->changed.notify_all();
    });

    bool triggerReached = false;
    bool detachedBeforeVisit = false;
    {
        std::unique_lock lock(probe->mutex);
        triggerReached = probe->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return probe->triggerReached || probe->teardownFinished; }
        ) && probe->triggerReached;
        detachedBeforeVisit = probe->detachedBeforeVisit;
        if (triggerReached) {
            probe->armedVisit = true;
        }
        else {
            probe->releaseVisit = true;
            probe->changed.notify_all();
        }
    }
    if (!triggerReached) {
        remover.join();
        FAIL() << "close teardown trigger did not fire";
    }

    std::string visitError;
    std::thread visitor([&] {
        try {
            application.signalRelabelDocument(*otherDoc);
        }
        catch (const Base::Exception& e) {
            visitError = e.what();
        }
        catch (...) {
            visitError = "unknown exception";
        }
    });

    bool observed = false;
    bool waited = false;
    bool finishedBeforeRelease = false;
    bool destructorStartedBeforeWithdrawal = false;
    bool destroyedBeforeWithdrawal = false;
    {
        std::unique_lock lock(probe->mutex);
        observed = probe->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return probe->withdrawalWaiting || probe->teardownFinished; }
        );
        waited = probe->withdrawalWaiting;
        finishedBeforeRelease = probe->teardownFinished;
        destructorStartedBeforeWithdrawal = probe->destructorStartedBeforeWithdrawal
            || (probe->teardownFinished && probe->destructorStarted);
        destroyedBeforeWithdrawal = probe->destroyedBeforeWithdrawal
            || (probe->teardownFinished && probe->expressionDestroyed);
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(detachedBeforeVisit);
    EXPECT_TRUE(observed);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(finishedBeforeRelease);
    EXPECT_FALSE(destructorStartedBeforeWithdrawal);
    EXPECT_FALSE(destroyedBeforeWithdrawal);
    EXPECT_TRUE(visitError.empty()) << visitError;
}

TEST_F(ExpressionRegistryTest, unattachedOwnerContainerWithdrawWaitsForUnpinnedVisit)
{
    auto unattached = std::make_unique<App::FeatureTest>();
    ASSERT_FALSE(App::Internal::recomputeObjectAttachment(unattached.get()).has_value());
    const auto probe = std::make_shared<RemovedOwnerProbe>();
    const auto path = App::ObjectIdentifier::parse(object, "Float");
    object->setExpression(
        path,
        std::make_shared<RemovedOwnerExpression>(object, probe, std::function<void()> {})
    );
    unattached->ExpressionEngine.Paste(object->ExpressionEngine);
    object->setExpression(path, {});

    activeRemovedOwnerProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(removedOwnerWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeRemovedOwnerProbe.store(nullptr, std::memory_order_release);
    });

    std::string visitError;
    std::thread visitor([&] {
        try {
            App::GetApplication().signalRelabelDocument(*doc);
        }
        catch (const Base::Exception& e) {
            visitError = e.what();
        }
        catch (...) {
            visitError = "unknown exception";
        }
    });
    bool entered = false;
    {
        std::unique_lock lock(probe->mutex);
        entered = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->visitEntered;
        });
        if (!entered) {
            probe->releaseVisit = true;
            probe->changed.notify_all();
        }
    }
    if (!entered) {
        visitor.join();
        FAIL() << "visit did not enter unattached owner";
    }

    std::thread remover([&] {
        unattached.reset();
        std::lock_guard lock(probe->mutex);
        probe->purgeFinished = true;
        probe->changed.notify_all();
    });
    bool observed = false;
    bool waited = false;
    bool finishedBeforeRelease = false;
    {
        std::unique_lock lock(probe->mutex);
        observed = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->withdrawalWaiting || probe->purgeFinished;
        });
        waited = probe->withdrawalWaiting;
        finishedBeforeRelease = probe->purgeFinished;
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(observed);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(finishedBeforeRelease);
    EXPECT_FALSE(probe->destroyedBeforeWithdrawal);
    EXPECT_TRUE(visitError.empty()) << visitError;
}

TEST_F(ExpressionRegistryTest, cancelledAddAndRemoveInOneTransactionWaitsForUnpinnedVisit)
{
    auto& application = App::GetApplication();
    const std::string otherName = application.getUniqueDocumentName("registry-txcancel-relabel");
    auto* otherDoc = application.newDocument(otherName.c_str(), "testUser");
    ASSERT_NE(otherDoc, nullptr);
    const auto closeOther = qScopeGuard([&] { application.closeDocument(otherName.c_str()); });
    otherDoc->Label.setValue("registry-txcancel-relabel-updated");

    const auto probe = std::make_shared<TeardownWaitProbe>();
    auto owned = std::make_unique<DestructorTrackerObject>(probe);
    auto* targetObj = owned.get();
    ASSERT_NE(targetObj->addDynamicProperty("App::PropertyFloat", "Float"), nullptr);
    const auto sourcePath = App::ObjectIdentifier::parse(object, "Float");
    object->setExpression(
        sourcePath,
        std::make_shared<CopyDestroyTriggerExpression>(object, targetObj, probe, false)
    );
    targetObj->ExpressionEngine.Paste(object->ExpressionEngine);
    object->setExpression(sourcePath, {});

    doc->openTransaction("AddAndRemoveOneTransaction");
    const auto finishTransaction = qScopeGuard([&] { doc->commitTransaction(); });
    ASSERT_TRUE(doc->addObject(targetObj, "CancelledInTx"));
    owned.release();
    const std::string targetName = targetObj->getNameInDocument();
    // Replaces the initial expression so the transaction holds a copy of
    // CopyDestroyTriggerExpression, whose destructor runs in Transaction::addObjectNew
    // right after detach and right before withdrawExpressionOwner/delete.
    targetObj->setExpression(
        App::ObjectIdentifier::parse(targetObj, "Float"),
        std::make_shared<BlockingTeardownExpression>(targetObj, probe)
    );

    activeTeardownWaitProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(teardownWaitWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeTeardownWaitProbe.store(nullptr, std::memory_order_release);
    });

    {
        std::lock_guard lock(probe->mutex);
        probe->armedTrigger = true;
    }

    std::thread remover([&] {
        doc->removeObject(targetName.c_str());
        std::lock_guard lock(probe->mutex);
        probe->teardownFinished = true;
        probe->changed.notify_all();
    });

    bool triggerReached = false;
    bool detachedBeforeVisit = false;
    {
        std::unique_lock lock(probe->mutex);
        triggerReached = probe->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return probe->triggerReached || probe->teardownFinished; }
        ) && probe->triggerReached;
        detachedBeforeVisit = probe->detachedBeforeVisit;
        if (triggerReached) {
            probe->armedVisit = true;
        }
        else {
            probe->releaseVisit = true;
            probe->changed.notify_all();
        }
    }
    if (!triggerReached) {
        remover.join();
        FAIL() << "cancelled transaction trigger did not fire";
    }

    std::string visitError;
    std::thread visitor([&] {
        try {
            application.signalRelabelDocument(*otherDoc);
        }
        catch (const Base::Exception& e) {
            visitError = e.what();
        }
        catch (...) {
            visitError = "unknown exception";
        }
    });

    bool observed = false;
    bool waited = false;
    bool finishedBeforeRelease = false;
    bool destructorStartedBeforeWithdrawal = false;
    bool destroyedBeforeWithdrawal = false;
    {
        std::unique_lock lock(probe->mutex);
        observed = probe->changed.wait_for(
            lock,
            std::chrono::seconds(30),
            [&] { return probe->withdrawalWaiting || probe->teardownFinished; }
        );
        waited = probe->withdrawalWaiting;
        finishedBeforeRelease = probe->teardownFinished;
        destructorStartedBeforeWithdrawal = probe->destructorStartedBeforeWithdrawal
            || (probe->teardownFinished && probe->destructorStarted);
        destroyedBeforeWithdrawal = probe->destroyedBeforeWithdrawal
            || (probe->teardownFinished && probe->expressionDestroyed);
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(detachedBeforeVisit);
    EXPECT_TRUE(observed);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(finishedBeforeRelease);
    EXPECT_FALSE(destructorStartedBeforeWithdrawal);
    EXPECT_FALSE(destroyedBeforeWithdrawal);
    EXPECT_TRUE(visitError.empty()) << visitError;
}

namespace
{
struct RealSnapshotProbe
{
    std::mutex mutex;
    std::condition_variable changed;
    bool visitEntered = false;
    bool releaseVisit = false;
    bool expressionDestroyed = false;
    bool withdrawalWaited = false;
    bool destroyedBeforeWithdrawal = false;
    bool removalFinished = false;
};

class BlockingSnapshotExpression final: public App::NumberExpression
{
public:
    BlockingSnapshotExpression(const App::DocumentObject* owner,
                               bool copied,
                               std::shared_ptr<RealSnapshotProbe> probe)
        : App::NumberExpression(owner, Base::Quantity(1.0))
        , copied(copied)
        , probe(std::move(probe))
    {}

    ~BlockingSnapshotExpression() override
    {
        if (blocked) {
            std::lock_guard lock(probe->mutex);
            probe->expressionDestroyed = true;
            probe->changed.notify_all();
        }
    }

protected:
    App::Expression* _copy() const override
    {
        return new BlockingSnapshotExpression(getOwner(), true, probe);
    }

    bool _relabeledDocument(const std::string&,
                            const std::string&,
                            App::ExpressionVisitor&) override
    {
        if (copied) {
            std::unique_lock lock(probe->mutex);
            blocked = true;
            probe->visitEntered = true;
            probe->changed.notify_all();
            probe->changed.wait(lock, [&] { return probe->releaseVisit; });
        }
        return false;
    }

private:
    bool copied;
    bool blocked = false;
    std::shared_ptr<RealSnapshotProbe> probe;
};

std::atomic<RealSnapshotProbe*> activeRealSnapshotProbe {nullptr};

void realSnapshotWithdrawHook()
{
    auto* probe = activeRealSnapshotProbe.load(std::memory_order_acquire);
    if (!probe) {
        return;
    }
    std::lock_guard lock(probe->mutex);
    probe->withdrawalWaited = true;
    probe->destroyedBeforeWithdrawal = probe->expressionDestroyed;
    probe->changed.notify_all();
}
}  // namespace

struct RealSnapshotOutcome
{
    bool waited = false;
    bool destroyedBeforeWithdrawal = false;
    bool timedOut = false;
};

static RealSnapshotOutcome withdrawTransactionSnapshot(
    App::Document& doc,
    const std::shared_ptr<RealSnapshotProbe>& probe,
    std::unique_ptr<App::Transaction> transaction)
{
    RealSnapshotOutcome outcome;
    activeRealSnapshotProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(realSnapshotWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeRealSnapshotProbe.store(nullptr, std::memory_order_release);
    });

    std::thread visitor([&] { App::GetApplication().signalRelabelDocument(doc); });
    {
        std::unique_lock lock(probe->mutex);
        if (!probe->changed.wait_for(
                lock,
                std::chrono::seconds(30),
                [&] { return probe->visitEntered; }
            )) {
            probe->releaseVisit = true;
            probe->changed.notify_all();
            lock.unlock();
            visitor.join();
            transaction.reset();
            outcome.timedOut = true;
            return outcome;
        }
    }

    std::thread remover([&] {
        transaction.reset();
        std::lock_guard lock(probe->mutex);
        probe->removalFinished = true;
        probe->changed.notify_all();
    });
    {
        std::unique_lock lock(probe->mutex);
        if (!probe->changed.wait_for(
                lock,
                std::chrono::seconds(30),
                [&] { return probe->withdrawalWaited || probe->removalFinished; }
            )) {
            outcome.timedOut = true;
        }
        outcome.waited = probe->withdrawalWaited;
        outcome.destroyedBeforeWithdrawal = probe->destroyedBeforeWithdrawal;
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();
    return outcome;
}

enum class SnapshotSite { SetProperty, ArrangeMove, AddOrRemove };

class RealSnapshotSiteTest: public ::testing::Test,
                            public ::testing::WithParamInterface<SnapshotSite>
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        name = App::GetApplication().getUniqueDocumentName("registry-real");
        doc = App::GetApplication().newDocument(name.c_str(), "testUser");
        ASSERT_NE(doc, nullptr);
        object = doc->addObject("App::FeatureTest");
        target = doc->addObject("App::FeatureTest");
        ASSERT_NE(object, nullptr);
        ASSERT_NE(target, nullptr);
        doc->Label.setValue("registry-relabelled");
        probe = std::make_shared<RealSnapshotProbe>();
        const auto path = App::ObjectIdentifier::parse(object, "Float");
        object->setExpression(
            path,
            std::make_shared<BlockingSnapshotExpression>(object, false, probe)
        );
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(name.c_str());
    }

    std::unique_ptr<App::Transaction> snapshot(SnapshotSite site) const
    {
        auto transaction = std::make_unique<App::Transaction>();
        switch (site) {
            case SnapshotSite::SetProperty:
                transaction->addObjectChange(object, &object->ExpressionEngine);
                break;
            case SnapshotSite::ArrangeMove:
                transaction->arrangeMoveProperty(
                    object,
                    &object->ExpressionEngine,
                    target,
                    nullptr
                );
                break;
            case SnapshotSite::AddOrRemove:
                transaction->addOrRemoveProperty(object, &object->ExpressionEngine, false);
                break;
        }
        return transaction;
    }

    std::string name;
    App::Document* doc = nullptr;
    App::DocumentObject* object = nullptr;
    App::DocumentObject* target = nullptr;
    std::shared_ptr<RealSnapshotProbe> probe;
};

TEST_P(RealSnapshotSiteTest, realUndoCopyWaitsAndWithdrawsBeforeDerivedState)
{
    const auto outcome = withdrawTransactionSnapshot(*doc, probe, snapshot(GetParam()));
    EXPECT_FALSE(outcome.timedOut);
    EXPECT_TRUE(outcome.waited);
    EXPECT_FALSE(outcome.destroyedBeforeWithdrawal);
}

INSTANTIATE_TEST_SUITE_P(
    RealUndoCopies,
    RealSnapshotSiteTest,
    ::testing::Values(
        SnapshotSite::SetProperty,
        SnapshotSite::ArrangeMove,
        SnapshotSite::AddOrRemove
    )
);
#endif

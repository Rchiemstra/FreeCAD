// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentCommitCoordinator.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentHandle.h>
#include <App/DocumentObserverPython.h>
#include <App/DocumentRevisionIndex.h>
#include <App/DocumentWouldBlock.h>
#include <App/Expression.h>
#include <App/FeatureTest.h>
#include <App/ObjectIdentifier.h>
#include <App/MutationClassification.h>
#include <Base/Exception.h>
#include <App/PropertyStandard.h>
#include <App/PropertyLinks.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>
#include <Base/Stream.h>
#include <Base/Tools.h>
#include <Base/Writer.h>
#include <Mod/Spreadsheet/App/Sheet.h>
#include <Mod/Spreadsheet/App/Cell.h>
#include <Mod/Spreadsheet/App/PropertySheet.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace App::Internal
{
// Use the existing private Document friend, solely in this test executable.
// No public API, asynchronous thread, or production granting helper is added.
class DocumentStructuralCompatibilityTestAccess
{
public:
    static void withStableRead(Document& document, const std::function<void()>& action)
    {
        document.beginCollaborationStableReadCapture();
        Base::ScopeGuard finish([&] { document.finishCollaborationStableReadCapture(); });
        action();
    }
};

class DocumentExecutionLaneTestAccess
{
public:
    static bool tryAcquireWriterExclusion(Document& document)
    {
        Document::WriterExclusionScope scope(document);
        return scope.acquired();
    }

    static void withWriterExclusion(Document& document, const std::function<void()>& action)
    {
        Document::WriterExclusionScope scope(document);
        if (!scope.acquired()) {
            throw Base::RuntimeError("writer exclusion was not acquired");
        }
        action();
    }
};
}  // namespace App::Internal

namespace
{
std::string dumpIntegerCommandValue(long value)
{
    App::PropertyInteger property;
    property.setValue(value);
    std::ostringstream stream(std::ios::binary);
    property.dumpToStream(stream, 1);
    return stream.str();
}


std::atomic<const App::DocumentObject*> cacheForeignProbe {nullptr};
std::atomic<const App::DocumentObject*> cacheLocalProbe {nullptr};
std::atomic<unsigned> cacheForeignReads {0};
std::atomic<unsigned> cacheLocalReads {0};

void countCacheProducerOwnerRead(const App::DocumentObject* object)
{
    if (object == cacheForeignProbe.load(std::memory_order_relaxed)) {
        cacheForeignReads.fetch_add(1, std::memory_order_relaxed);
    }
    if (object == cacheLocalProbe.load(std::memory_order_relaxed)) {
        cacheLocalReads.fetch_add(1, std::memory_order_relaxed);
    }
}

PyObject* beginCacheOwnerProbe(PyObject*, PyObject*)
{
    App::Internal::documentObjectGetDocumentTestHook().store(&countCacheProducerOwnerRead);
    Py_RETURN_NONE;
}

PyObject* endCacheOwnerProbe(PyObject*, PyObject*)
{
    App::Internal::documentObjectGetDocumentTestHook().store(nullptr);
    Py_RETURN_NONE;
}

PyMethodDef beginCacheProbeMethod = {"begin_cache_probe", beginCacheOwnerProbe, METH_NOARGS, nullptr};
PyMethodDef endCacheProbeMethod = {"end_cache_probe", endCacheOwnerProbe, METH_NOARGS, nullptr};

class PyObjectRef final
{
public:
    explicit PyObjectRef(PyObject* object = nullptr)
        : _object(object)
    {}

    ~PyObjectRef()
    {
        Py_XDECREF(_object);
    }

    PyObjectRef(const PyObjectRef&) = delete;
    PyObjectRef& operator=(const PyObjectRef&) = delete;

    [[nodiscard]] PyObject* get() const noexcept
    {
        return _object;
    }

private:
    PyObject* _object;
};

class PythonDocumentObserverGuard final
{
public:
    explicit PythonDocumentObserverGuard(PyObject* observer)
        : _observer(observer)
    {
        App::DocumentObserverPython::addObserver(_observer);
    }

    ~PythonDocumentObserverGuard()
    {
        App::DocumentObserverPython::removeObserver(_observer);
    }

    PythonDocumentObserverGuard(const PythonDocumentObserverGuard&) = delete;
    PythonDocumentObserverGuard& operator=(const PythonDocumentObserverGuard&) = delete;

private:
    Py::Object _observer;
};

class ScopedTemporaryDirectory final
{
public:
    explicit ScopedTemporaryDirectory(const std::string& prefix)
        : path(std::filesystem::temp_directory_path()
               / (prefix
                  + std::to_string(
                      std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        std::filesystem::create_directories(path);
    }

    ~ScopedTemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

bool tryWriterExclusionOnOtherThread(App::Document& document)
{
    bool acquired = false;
    std::thread probe([&] {
        acquired = App::Internal::DocumentExecutionLaneTestAccess::tryAcquireWriterExclusion(document);
    });
    probe.join();
    return acquired;
}

thread_local const App::DocumentObject* writerProbeSheet = nullptr;
thread_local App::Document* writerProbeDocument = nullptr;
thread_local unsigned writerProbeCalls = 0;
thread_local bool writerProbeLeaked = false;

void probeWriterExclusionOnGetDocument(const App::DocumentObject* object)
{
    if (object != writerProbeSheet) {
        return;
    }
    const unsigned call = writerProbeCalls++;
    if (call > 0 && writerProbeDocument && tryWriterExclusionOnOtherThread(*writerProbeDocument)) {
        writerProbeLeaked = true;
    }
}

class FailureIntegerCommandProbe final
{
public:
    FailureIntegerCommandProbe(App::Document& document, App::FeatureTest& failure)
        : _document(document)
        , _failure(failure)
        , _handle(document.executionHandle())
    {
        _failure.Integer.setValue(1);
        const auto key = App::DocumentRevisionKey::objectProperty("Failure", "Integer");
        _command.kind = App::DocumentCommandKind::Edit;
        _command.document = _handle.identity();
        _command.expectedRevisions = document.collaborationRevisions().capture({key});
        _command.edit = App::DocumentCommandEditPayload {};
        _command.edit->operationId = "spreadsheet-writer-refusal";
        App::DocumentCommandPropertyValue value;
        value.stableObjectIdentity = document.collaborationObjectIdentity(failure);
        value.propertyName = "Integer";
        value.copiedValue = dumpIntegerCommandValue(7);
        _command.edit->propertyValues.push_back(std::move(value));
    }

    void submit()
    {
        if (handled.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const auto outcome = _handle.trySubmit(std::move(_command));
        accepted = outcome.accepted();
        if (!accepted) {
            return;
        }
        App::DocumentCommandHandle commandHandle(outcome.commandId, _handle.identity());
        auto* lane = _document.executionLane();
        if (!lane) {
            waitFailure = "document has no execution lane";
            return;
        }
        try {
            auto settled = lane->postToOwnerWhenIdle([] {});
            if (settled.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
                != std::future_status::ready) {
                waitFailure = "timed out waiting for the accepted command to become terminal";
                return;
            }
        }
        catch (const App::DocumentWouldBlock& error) {
            waitFailure = std::string("could not post idle work to the execution lane: ")
                + error.what();
            return;
        }
        snapshot = commandHandle.status();
        terminal = snapshot.terminal();
    }

    void expectWriterRefused()
    {
        EXPECT_TRUE(accepted);
        ASSERT_TRUE(waitFailure.empty()) << waitFailure;
        EXPECT_TRUE(terminal);
        EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
        EXPECT_NE(snapshot.diagnostic.find("writer"), std::string::npos) << snapshot.diagnostic;
        EXPECT_EQ(_failure.Integer.getValue(), 1);
    }

    bool accepted {false};
    bool terminal {false};
    std::string waitFailure;
    App::DocumentCommandSnapshot snapshot;
    std::atomic<bool> handled {false};

private:
    App::Document& _document;
    App::FeatureTest& _failure;
    App::DocumentHandle _handle;
    App::DocumentCommand _command;
};

class SpreadsheetCollaborationCompatibilityTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _documentName =
            App::GetApplication().getUniqueDocumentName("spreadsheetCollaboration");
        _document = App::GetApplication().newDocument(
            _documentName.c_str(), "Spreadsheet collaboration test");
        _sheet = freecad_cast<Spreadsheet::Sheet*>(
            _document->addObject("Spreadsheet::Sheet", "Sheet"));
        ASSERT_NE(_sheet, nullptr);
        _failure = freecad_cast<App::FeatureTest*>(
            _document->addObject("App::FeatureTest", "Failure"));
        ASSERT_NE(_failure, nullptr);
        _failure->Source1.setValue(_sheet);
        _document->recompute();

        const auto identity = _document->collaborationIdentity();
        _cursor.documentInstanceId = identity.instanceId;
        _cursor.lifecycleEpoch = identity.lifecycleEpoch;
        _cursor.afterSequence = _document->collaborationRevisions()
                                    .pollPublications(_cursor, 0)
                                    .latestSequence;
    }

    void TearDown() override
    {
        if (_document) {
            App::GetApplication().closeDocument(_documentName.c_str());
        }
        // The last Python error keeps its traceback for post-mortem debugging, and the traceback's
        // frames keep the producer of a failed execute() alive. Replace it with an error that has none.
        Base::PyGILStateLocker gil;
        PyErr_SetString(PyExc_RuntimeError, "release the last traceback");
        static_cast<void>(Base::PyException());
        PySys_SetObject("last_traceback", nullptr);
    }

    App::DocumentCommitResult commitCell(const char* address, const char* value)
    {
        App::CollaborationCompatibilityMutation mutation;
        mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
        return _document->collaborationService().commitCompatibilityMutation(
            std::move(mutation), [this, address, value] { _sheet->setCell(address, value); });
    }

    void expectSingleSpreadsheetPublication(bool expectedDocumentStructure = false)
    {
        const auto poll = _document->collaborationRevisions().pollPublications(_cursor);
        ASSERT_EQ(poll.events.size(), 1U);
        std::ostringstream revisionKeys;
        for (const auto& change : poll.events.front().changes) {
            revisionKeys << "kind=" << static_cast<int>(change.key.kind)
                         << ",subject=" << change.key.subject
                         << ",propertyName=" << change.key.propertyName
                         << ",stableIDpresent=" << change.stableObjectIdentity.has_value() << "; ";
        }
        ASSERT_EQ(poll.events.front().changes.size(), expectedDocumentStructure ? 3U : 2U)
            << revisionKeys.str();

        const auto& changes = poll.events.front().changes;
        const auto find = [&](const App::DocumentRevisionKey& key) {
            return std::ranges::find_if(changes, [&](const auto& change) {
                return change.key == key;
            });
        };
        const auto wildcard = find(App::DocumentRevisionKey::unknownModelMutation());
        const auto structure =
            find(App::DocumentRevisionKey::objectStructure(_sheet->getNameInDocument()));
        ASSERT_NE(wildcard, changes.end());
        ASSERT_NE(structure, changes.end());
        const auto count = [&](const App::DocumentRevisionKey& key) {
            return std::ranges::count_if(changes, [&](const auto& change) {
                return change.key == key;
            });
        };
        EXPECT_EQ(count(wildcard->key), 1);
        EXPECT_EQ(count(structure->key), 1);
        EXPECT_TRUE(wildcard->key.subject.empty());
        EXPECT_TRUE(wildcard->key.propertyName.empty());
        EXPECT_TRUE(structure->key.propertyName.empty());
        EXPECT_FALSE(wildcard->stableObjectIdentity.has_value());
        const auto documentKey = App::DocumentRevisionKey::documentStructure();
        if (expectedDocumentStructure) {
            const auto documentStructure = find(documentKey);
            ASSERT_NE(documentStructure, changes.end());
            EXPECT_EQ(count(documentKey), 1);
            EXPECT_TRUE(documentStructure->key.subject.empty());
            EXPECT_TRUE(documentStructure->key.propertyName.empty());
            EXPECT_FALSE(documentStructure->stableObjectIdentity.has_value());
        }
        else {
            EXPECT_EQ(count(documentKey), 0);
        }
        EXPECT_EQ(structure->stableObjectIdentity,
                  _document->collaborationObjectIdentity(*_sheet));
        _cursor = poll.nextCursor;
    }


    // A supported public FeaturePython producer executes on a different object
    // from its target sheet, just as ArchReport does. No private grant is used.
    App::DocumentObject* makeCellClearProducer(bool captureDerived = false,
                                               bool requireDerivedSuccess = false)
    {
        auto* producer = _document->addObject("App::FeaturePython", "CellClearProducer");
        auto* target = static_cast<App::PropertyLink*>(
            producer->addDynamicProperty("App::PropertyLink", "Target"));
        target->setValue(_sheet);
        Base::PyGILStateLocker gil;
        PyObjectRef globals(PyDict_New());
        PyObjectRef object(producer->getPyObject());
        PyObjectRef moduleName(PyUnicode_FromString("spreadsheet_cell_clear_tests"));
        if (!globals.get() || !object.get() || !moduleName.get()
            || PyDict_SetItemString(globals.get(), "__name__", moduleName.get()) != 0
            || PyDict_SetItemString(globals.get(), "__builtins__", PyEval_GetBuiltins()) != 0
            || PyDict_SetItemString(globals.get(), "producer", object.get()) != 0) {
            throw std::runtime_error("could not create cell-clear producer globals");
        }
        PyObjectRef installed(PyRun_String(
            "class CellClearProxy:\n"
            "    armed = False\n"
            "    errors = ()\n"
            "    clear_address = 'A1'\n"
            "    capture_derived = False\n"
            "    derived_snapshot = ()\n"
            "    denial_snapshot = ()\n"
            "    denial_snapshots = 0\n"
            "    derived_input = '=6+7'\n"
            "    require_derived_success = False\n"
            "    before_recompute = None\n"
            "    after_recompute = None\n"
            "    def execute(self, obj):\n"
            "        if not self.armed:\n"
            "            return\n"
            "        self.armed = False\n"
            "        try:\n"
            "            obj.Target.clear(self.clear_address)\n"
            "        except Exception as exc:\n"
            "            self.errors = (str(exc), obj.Target.getContents('A1'),\n"
            "                           'A1' in obj.Target.PropertiesList,\n"
            "                           obj.Target.getAlias('A1'),\n"
            "                           getattr(obj.Target, 'A1', None),\n"
            "                           'B1' in obj.Target.PropertiesList,\n"
            "                           getattr(obj.Target, 'B1', None))\n"
            "            raise\n"
            "        obj.Target.set('A1', '13')\n"
            "        if self.capture_derived:\n"
            "            obj.Target.set('A1', 'Amount')\n"
            "            obj.Target.set('A2', self.derived_input)\n"
            "        if self.before_recompute: self.before_recompute()\n"
            "        try:\n"
            "            refreshed = obj.Target.recompute()\n"
            "        finally:\n"
            "            if self.after_recompute: self.after_recompute()\n"
            "        if self.require_derived_success and not refreshed:\n"
            "            self.denial_snapshot = (refreshed,\n"
            "                'A2' in obj.Target.PropertiesList,\n"
            "                getattr(obj.Target, 'A2', None), obj.Target.getContents('A2'),\n"
            "                obj.Document.Recomputing, 'Recompute' in obj.State,\n"
            "                'Recompute' in obj.Target.State, obj.Target.isValid(),\n"
            "                obj.Target.getStatusString())\n"
            "            self.denial_snapshots += 1\n"
            "            raise RuntimeError('native derived cache refresh was denied')\n"
            "        if self.capture_derived:\n"
            "            self.derived_snapshot = (getattr(obj.Target, 'A1', None),\n"
            "                getattr(obj.Target, 'A2', None),\n"
            "                'A3' in obj.Target.PropertiesList, obj.Target.getContents('A3'))\n"
            "            obj.Target.purgeTouched()\n"
            "producer.Proxy = CellClearProxy()\n",
            Py_file_input, globals.get(), globals.get()));
        if (!installed.get()) {
            PyErr_Print();
            throw std::runtime_error("could not install cell-clear producer proxy");
        }
        // The proxy's methods keep the globals alive, so a reference back to the producer would be a
        // cycle that outlives the document.
        if (PyDict_DelItemString(globals.get(), "producer") != 0) {
            PyErr_Print();
            throw std::runtime_error("could not release cell-clear producer");
        }
        if (captureDerived) {
            PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
            if (!proxy.get()
                || PyObject_SetAttrString(proxy.get(), "capture_derived", Py_True) != 0) {
                throw std::runtime_error("could not enable derived cache capture");
            }
        }
        if (requireDerivedSuccess) {
            PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
            if (!proxy.get()
                || PyObject_SetAttrString(proxy.get(), "require_derived_success", Py_True) != 0) {
                throw std::runtime_error("could not require derived cache success");
            }
        }
        _document->recompute();
        return producer;
    }

    void setProducerClearAddress(App::DocumentObject* producer, const char* address)
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        PyObjectRef value(PyUnicode_FromString(address));
        ASSERT_NE(proxy.get(), nullptr);
        ASSERT_NE(value.get(), nullptr);
        ASSERT_EQ(PyObject_SetAttrString(proxy.get(), "clear_address", value.get()), 0);
    }

    // The proxy records these values in its first exception handler, before
    // FeaturePython/coordinator error handling, rollback, or deferred observers.
    void expectProducerErrorSnapshot(App::DocumentObject* producer, const char* content,
                                     bool hasA1, const char* alias, long cache,
                                     bool renamed = false)
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        ASSERT_NE(proxy.get(), nullptr);
        PyObjectRef errors(PyObject_GetAttrString(proxy.get(), "errors"));
        ASSERT_NE(errors.get(), nullptr);
        ASSERT_TRUE(PyTuple_Check(errors.get()));
        ASSERT_EQ(PyTuple_Size(errors.get()), 7);
        ASSERT_TRUE(PyUnicode_Check(PyTuple_GetItem(errors.get(), 0)));
        EXPECT_GT(PyUnicode_GetLength(PyTuple_GetItem(errors.get(), 0)), 0);
        EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(errors.get(), 1)), content);
        EXPECT_EQ(PyObject_IsTrue(PyTuple_GetItem(errors.get(), 2)), hasA1 ? 1 : 0);
        if (alias) {
            EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(errors.get(), 3)), alias);
        }
        if (hasA1) {
            EXPECT_EQ(PyLong_AsLong(PyTuple_GetItem(errors.get(), 4)), cache);
        }
        if (renamed) {
            EXPECT_EQ(PyObject_IsTrue(PyTuple_GetItem(errors.get(), 5)), 1);
            EXPECT_EQ(PyLong_AsLong(PyTuple_GetItem(errors.get(), 6)), cache);
        }
        EXPECT_FALSE(PyErr_Occurred());
    }

    void armCellClearProducer(App::DocumentObject* producer)
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        ASSERT_NE(proxy.get(), nullptr);
        ASSERT_EQ(PyObject_SetAttrString(proxy.get(), "armed", Py_True), 0);
    }

    App::DocumentCommitResult commitProducer(App::DocumentObject* producer,
                                            bool fail = false)
    {
        armCellClearProducer(producer);
        App::CollaborationCompatibilityMutation mutation;
        mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
        return _document->collaborationService().commitCompatibilityMutation(
            std::move(mutation), [&, fail] {
                producer->touch();
                if (fail) {
                    _failure->ExceptionType.setValue(1);
                }
            });
    }

    void useLiteralDerivedInput(App::DocumentObject* producer)
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        PyObjectRef value(PyUnicode_FromString("13"));
        ASSERT_NE(proxy.get(), nullptr);
        ASSERT_NE(value.get(), nullptr);
        ASSERT_EQ(PyObject_SetAttrString(proxy.get(), "derived_input", value.get()), 0);
    }

    void expectUnadoptedDerivedReuseDenied(short flags, long initialValue)
    {
        // Settle ALL ordinary executes before inserting the custom A2. Only
        // A1 is seeded/cleared; clearing A2 would test the old removal gate.
        _sheet->setCell("A1", "7");
        ASSERT_TRUE(_document->recompute());
        auto* producer = makeCellClearProducer(true, true);
        useLiteralDerivedInput(producer);
        ASSERT_EQ(_sheet->getPropertyByName("A2"), nullptr);
        ASSERT_EQ(_sheet->getCell(App::CellAddress("A2")), nullptr);
        auto* raw = _sheet->addDynamicProperty(
            "App::PropertyInteger", "A2", nullptr, nullptr, flags);
        ASSERT_NE(raw, nullptr);
        static_cast<App::PropertyInteger*>(raw)->setValue(initialValue);
        const auto propertyId = raw->getID();
        const auto propertyType = raw->getTypeId();
        ASSERT_EQ(propertyType, App::PropertyInteger::getClassTypeId());
        ASSERT_EQ(_sheet->App::PropertyContainer::getDynamicPropertyByName("A2"), raw);
        ASSERT_EQ(raw->getContainer(), _sheet);
        ASSERT_STREQ(raw->getName(), "A2");
        ASSERT_EQ(static_cast<App::PropertyInteger*>(raw)->getValue(), initialValue);
        App::CellAddress mapped;
        ASSERT_FALSE(_sheet->getCellAddress(raw, mapped));
        // The raw setter touched the sheet, but there is no A2 cell input yet.
        // Exclude that setup touch so no ordinary execute can adopt the raw
        // property before the producer's authoritative nested refresh.
        _sheet->purgeTouched();
        ASSERT_EQ(_sheet->mustRecompute(), 0);
        ASSERT_FALSE(_document->mustExecute());
        _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;

        armCellClearProducer(producer);
        producer->touch();
        _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
        bool hasError = false;
        // The int return counts executions; hasError reports failure separately.
        static_cast<void>(_document->recompute({}, false, &hasError)); // ONE public call.
        EXPECT_TRUE(hasError);
        {
            Base::PyGILStateLocker gil;
            PyObjectRef object(producer->getPyObject());
            PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
            ASSERT_NE(proxy.get(), nullptr);
            PyObjectRef count(PyObject_GetAttrString(proxy.get(), "denial_snapshots"));
            ASSERT_NE(count.get(), nullptr);
            ASSERT_TRUE(PyLong_Check(count.get()));
            EXPECT_EQ(PyLong_AsLong(count.get()), 1);
            PyObjectRef snapshot(PyObject_GetAttrString(proxy.get(), "denial_snapshot"));
            ASSERT_NE(snapshot.get(), nullptr);
            ASSERT_TRUE(PyTuple_Check(snapshot.get()));
            ASSERT_EQ(PyTuple_Size(snapshot.get()), 9);
            // Captured immediately AFTER target.recompute() returned false,
            // before the producer raises or returns and before continuation
            // or observers. The private derived ScopeGuard has CLOSED here.
            // False plus this exact private diagnostic proves adapter entry;
            // the coordinator's unsupported nested recompute returns true.
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 0)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 0), Py_False);
            ASSERT_TRUE(PyUnicode_Check(PyTuple_GetItem(snapshot.get(), 8)));
            EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(snapshot.get(), 8)),
                "native spreadsheet cache reuse requires its exact owned native entry");
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 1)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 1), Py_True);
            ASSERT_TRUE(PyLong_Check(PyTuple_GetItem(snapshot.get(), 2)));
            EXPECT_EQ(PyLong_AsLong(PyTuple_GetItem(snapshot.get(), 2)), initialValue);
            ASSERT_TRUE(PyUnicode_Check(PyTuple_GetItem(snapshot.get(), 3)));
            EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(snapshot.get(), 3)), "13");
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 4)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 4), Py_True);
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 5)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 5), Py_True);
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 6)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 6), Py_False);
            ASSERT_TRUE(PyBool_Check(PyTuple_GetItem(snapshot.get(), 7)));
            EXPECT_EQ(PyTuple_GetItem(snapshot.get(), 7), Py_False);
            EXPECT_FALSE(PyErr_Occurred());
        }
        // Public recompute commits modelling failures and reports hasError;
        // unlike an eager compatibility edit it does not roll back cell input.
        // Python has no raw address-map hook: native identity and ownership
        // below are FINAL observations, not snapshots of the live derived scope.
        EXPECT_TRUE(producer->isError());
        auto* retained = _sheet->App::PropertyContainer::getDynamicPropertyByName("A2");
        ASSERT_EQ(retained, raw);
        ASSERT_NE(retained, nullptr);
        EXPECT_EQ(retained->getID(), propertyId);
        ASSERT_EQ(retained->getTypeId(), propertyType);
        EXPECT_EQ(retained->getContainer(), _sheet);
        EXPECT_STREQ(retained->getName(), "A2");
        EXPECT_EQ(static_cast<App::PropertyInteger*>(retained)->getValue(), initialValue);
        EXPECT_FALSE(_sheet->getCellAddress(retained, mapped));
        EXPECT_EQ(_sheet->getPropertyByName("Borrowed"), nullptr);
        auto* retainedInput = _sheet->getCell(App::CellAddress("A2"));
        ASSERT_NE(retainedInput, nullptr);
        std::string content;
        retainedInput->getStringContent(content);
        EXPECT_EQ(content, "13");
        EXPECT_FALSE(_document->hasPendingTransaction());
    }

    void expectAdoptedDerivedReuseRefreshes(bool persistent)
    {
        _sheet->setCell("A1", "7");
        App::Property* adopted = nullptr;
        if (persistent) {
            adopted = _sheet->addDynamicProperty("App::PropertyInteger", "A2");
            ASSERT_NE(adopted, nullptr);
            static_cast<App::PropertyInteger*>(adopted)->setValue(101);
            App::CellAddress mapped;
            ASSERT_FALSE(_sheet->getCellAddress(adopted, mapped));
        }
        _sheet->setCell("A2", "7");
        ASSERT_TRUE(_document->recompute()); // Legacy same-type adoption.
        if (!persistent) {
            adopted = _sheet->App::PropertyContainer::getDynamicPropertyByName("A2");
        }
        ASSERT_NE(adopted, nullptr);
        ASSERT_EQ(_sheet->App::PropertyContainer::getDynamicPropertyByName("A2"), adopted);
        const auto propertyId = adopted->getID();
        const auto propertyType = adopted->getTypeId();
        ASSERT_EQ(propertyType, App::PropertyInteger::getClassTypeId());
        App::CellAddress mapped;
        ASSERT_TRUE(_sheet->getCellAddress(adopted, mapped));
        ASSERT_EQ(mapped, App::CellAddress("A2"));
        EXPECT_EQ(static_cast<App::PropertyInteger*>(adopted)->getValue(), 7);
        EXPECT_EQ(adopted->getType() & App::Prop_NoPersist,
                  persistent ? 0 : App::Prop_NoPersist);
        // Static type flags and runtime editor statuses are distinct. Preserve
        // the measured native/adopted state instead of guessing either status.
        const auto propertyFlags = adopted->getType();
        const bool readOnly = adopted->testStatus(App::Property::ReadOnly);
        const bool hidden = adopted->testStatus(App::Property::Hidden);
        auto* producer = makeCellClearProducer(true);
        useLiteralDerivedInput(producer);
        auto* dependent = freecad_cast<Spreadsheet::Sheet*>(
            _document->addObject("Spreadsheet::Sheet", "Dependent"));
        ASSERT_NE(dependent, nullptr);
        auto* anchor = static_cast<App::PropertyLink*>(
            dependent->addDynamicProperty("App::PropertyLink", "ProducerAnchor"));
        anchor->setValue(producer);
        dependent->setCell("A1", "=Sheet.A2*2");
        ASSERT_TRUE(_document->recompute());
        ASSERT_EQ(static_cast<App::PropertyInteger*>(dependent->getPropertyByName("A1"))
                      ->getValue(), 14);
        int snapshots = 0;
        fastsignals::scoped_connection connection = _sheet->cellUpdated.connect(
            [&](App::CellAddress address) {
                if (address != App::CellAddress("A2") || snapshots != 0
                    || !producer->testStatus(App::ObjectStatus::Recompute)) {
                    return;
                }
                ++snapshots;
                auto* current = _sheet->App::PropertyContainer::getDynamicPropertyByName("A2");
                EXPECT_EQ(current, adopted);
                if (current != adopted) {
                    return;
                }
                EXPECT_EQ(current->getID(), propertyId);
                EXPECT_EQ(current->getTypeId(), propertyType);
                EXPECT_EQ(current->getContainer(), _sheet);
                EXPECT_STREQ(current->getName(), "A2");
                EXPECT_EQ(current->getType(), propertyFlags);
                EXPECT_EQ(current->testStatus(App::Property::ReadOnly), readOnly);
                EXPECT_EQ(current->testStatus(App::Property::Hidden), hidden);
                EXPECT_EQ(static_cast<App::PropertyInteger*>(current)->getValue(), 13);
                EXPECT_TRUE(_sheet->getCellAddress(current, mapped));
                EXPECT_EQ(mapped, App::CellAddress("A2"));
            });
        armCellClearProducer(producer);
        producer->touch();
        ASSERT_TRUE(_document->recompute()); // ONE public call, no repair.
        EXPECT_EQ(snapshots, 1);
        auto* current = _sheet->App::PropertyContainer::getDynamicPropertyByName("A2");
        ASSERT_EQ(current, adopted);
        EXPECT_EQ(current->getID(), propertyId);
        EXPECT_EQ(current->getTypeId(), propertyType);
        EXPECT_EQ(current->getContainer(), _sheet);
        EXPECT_STREQ(current->getName(), "A2");
        EXPECT_EQ(current->getType(), propertyFlags);
        EXPECT_EQ(current->testStatus(App::Property::ReadOnly), readOnly);
        EXPECT_EQ(current->testStatus(App::Property::Hidden), hidden);
        EXPECT_EQ(static_cast<App::PropertyInteger*>(current)->getValue(), 13);
        ASSERT_TRUE(_sheet->getCellAddress(current, mapped));
        EXPECT_EQ(mapped, App::CellAddress("A2"));
        auto* output = freecad_cast<App::PropertyInteger*>(dependent->getPropertyByName("A1"));
        ASSERT_NE(output, nullptr);
        EXPECT_EQ(output->getValue(), 26);
        for (auto* object : {producer, static_cast<App::DocumentObject*>(_sheet),
                             static_cast<App::DocumentObject*>(dependent)}) {
            EXPECT_TRUE(object->isValid()) << _document->getErrorDescription(object);
            EXPECT_FALSE(object->isTouched());
            EXPECT_FALSE(object->isError());
        }
        EXPECT_FALSE(_document->mustExecute());
    }

    std::string cellText(const char* address)
    {
        auto* cell = _sheet->getCell(App::CellAddress(address));
        std::string text;
        if (cell) {
            cell->getStringContent(text);
        }
        return text;
    }

    std::string cellAlias(const char* address)
    {
        auto* cell = _sheet->getCell(App::CellAddress(address));
        std::string alias;
        if (cell) {
            cell->getAlias(alias);
        }
        return alias;
    }

    void seedSheet()
    {
        _sheet->setCell("A1", "7");
        _sheet->setAlias(App::CellAddress("A1"), "Amount");
        _sheet->setColumnWidth(0, 120);
        _sheet->setRowHeight(0, 44);
    }

    void expectWriterSpanBeforeNestedSetters(const std::function<void()>& operation)
    {
        writerProbeSheet = _sheet;
        writerProbeDocument = _document;
        writerProbeCalls = 0;
        writerProbeLeaked = false;
        auto& hook = App::Internal::documentObjectGetDocumentTestHook();
        auto* previous = hook.exchange(&probeWriterExclusionOnGetDocument, std::memory_order_acq_rel);
        {
            Base::ScopeGuard reset([&, previous] {
                hook.store(previous, std::memory_order_release);
                writerProbeSheet = nullptr;
                writerProbeDocument = nullptr;
            });
            operation();
        }
        ASSERT_GT(writerProbeCalls, 1U);
        EXPECT_FALSE(writerProbeLeaked);
        EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
    }

    void expectWriterSpanAtSecondDynamicPropertyRemoval(
        const char* firstPropertyName,
        const char* secondPropertyName,
        const std::function<void()>& operation
    )
    {
        bool probed = false;
        bool firstGone = false;
        bool acquiredDuring = true;
        fastsignals::scoped_connection connection
            = App::GetApplication().signalRemoveDynamicProperty.connect(
                [&](const App::Property& property) {
                    if (property.getContainer() != _sheet || property.getName() == nullptr
                        || std::strcmp(property.getName(), secondPropertyName) != 0 || probed) {
                        return;
                    }
                    probed = true;
                    firstGone = _sheet->getDynamicPropertyByName(firstPropertyName) == nullptr;
                    acquiredDuring = tryWriterExclusionOnOtherThread(*_document);
                }
            );
        operation();
        connection.disconnect();
        ASSERT_TRUE(probed);
        EXPECT_TRUE(firstGone);
        EXPECT_FALSE(acquiredDuring);
        EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
    }

    void expectWriterExclusionRefused(const std::function<void()>& operation)
    {
        seedSheet();
        auto* aliasProperty = _sheet->addDynamicProperty("App::PropertyString", "Amount");
        ASSERT_NE(aliasProperty, nullptr);
        App::Internal::DocumentExecutionLaneTestAccess::withWriterExclusion(*_document, [&] {
            bool threw = false;
            std::thread([&] {
                try {
                    operation();
                }
                catch (...) {
                    threw = true;
                }
            }).join();
            EXPECT_TRUE(threw);
            EXPECT_EQ(cellText("A1"), "7");
            EXPECT_EQ(cellAlias("A1"), "Amount");
            EXPECT_EQ(_sheet->getPropertyByName("Amount"), aliasProperty);
            EXPECT_EQ(_sheet->getColumnWidth(0), 120);
            EXPECT_EQ(_sheet->getRowHeight(0), 44);
        });
    }

    std::string snapshotSheetState()
    {
        std::ostringstream out;
        for (const auto& address : _sheet->getCells()->getUsedCells()) {
            const auto* cell = _sheet->getCell(address);
            if (!cell) {
                continue;
            }
            out << "cell " << address.toString() << '\n';
            cell->save(out, "", false);
        }
        out << "columns";
        for (const auto& [column, width] : _sheet->getColumnWidths()) {
            out << ' ' << column << ':' << width;
        }
        out << "\nrows";
        for (const auto& [row, height] : _sheet->getRowHeights()) {
            out << ' ' << row << ':' << height;
        }
        std::vector<std::pair<const char*, App::Property*>> properties;
        _sheet->getPropertyNamedList(properties);
        std::sort(properties.begin(), properties.end(), [](const auto& lhs, const auto& rhs) {
            return std::strcmp(lhs.first, rhs.first) < 0;
        });
        out << "\nproperties";
        for (const auto& [name, property] : properties) {
            out << ' ' << name << '@' << static_cast<const void*>(property);
        }
        out << '\n';
        return out.str();
    }

    void seedRefusalSheet()
    {
        _sheet->setCell("A1", "7");
        _sheet->setAlias(App::CellAddress("A1"), "Amount");
        _sheet->setCell("B1", "8");
        _sheet->setAlias(App::CellAddress("B1"), "Other");
        _sheet->setColumnWidth(0, 120);
        _sheet->setColumnWidth(1, 130);
        _sheet->setRowHeight(0, 44);
        _sheet->setRowHeight(1, 55);
        ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "Amount"), nullptr);
        ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "Other"), nullptr);
    }

    void expectWriterExclusionRefusedPreservingState(
        const std::function<void()>& operation,
        const std::function<void()>& setup = {}
    )
    {
        seedRefusalSheet();
        if (setup) {
            setup();
        }
        const std::string before = snapshotSheetState();
        App::Internal::DocumentExecutionLaneTestAccess::withWriterExclusion(*_document, [&] {
            bool threw = false;
            std::thread([&] {
                try {
                    operation();
                }
                catch (...) {
                    threw = true;
                }
            }).join();
            EXPECT_TRUE(threw);
            EXPECT_EQ(snapshotSheetState(), before);
        });
    }

    std::string _documentName;
    App::Document* _document {nullptr};
    Spreadsheet::Sheet* _sheet {nullptr};
    App::FeatureTest* _failure {nullptr};
    App::DocumentRevisionCursor _cursor;
};

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       authoritativeRecomputePublishesTransientCellSchema)
{
    const auto numericResult = commitCell("A1", "=1+2");
    ASSERT_EQ(numericResult.status, App::DocumentCommitStatus::Committed)
        << numericResult.message;
    auto* numeric = _sheet->getPropertyByName("A1");
    ASSERT_NE(numeric, nullptr);
    ASSERT_TRUE(numeric->is<App::PropertyInteger>());
    EXPECT_EQ(static_cast<App::PropertyInteger*>(numeric)->getValue(), 3);
    expectSingleSpreadsheetPublication();

    int removed = 0;
    int appended = 0;
    fastsignals::scoped_connection removeConnection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getContainer() == _sheet
                && property.getName() && std::strcmp(property.getName(), "A1") == 0) {
                ++removed;
                EXPECT_FALSE(_document->hasPendingTransaction());
            }
        });
    fastsignals::scoped_connection appendConnection =
        App::GetApplication().signalAppendDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getContainer() == _sheet
                && property.getName() && std::strcmp(property.getName(), "A1") == 0) {
                ++appended;
                EXPECT_FALSE(_document->hasPendingTransaction());
            }
        });

    Base::PyGILStateLocker gil;
    PyObject* mainModule = PyImport_AddModule("__main__");
    ASSERT_NE(mainModule, nullptr);
    PyObject* globals = PyModule_GetDict(mainModule);
    PyObjectRef pythonObserver(PyRun_String(
        "type('SpreadsheetObserver', (), {"
        "'removed': [], "
        "'slotRemoveDynamicProperty': "
        "lambda self, obj, name: self.removed.append(name)})()",
        Py_eval_input,
        globals,
        globals));
    ASSERT_NE(pythonObserver.get(), nullptr);
    PythonDocumentObserverGuard observerGuard(pythonObserver.get());

    const auto stringResult = commitCell("A1", "text");
    ASSERT_EQ(stringResult.status, App::DocumentCommitStatus::Committed)
        << stringResult.message;
    auto* text = _sheet->getPropertyByName("A1");
    ASSERT_NE(text, nullptr);
    ASSERT_TRUE(text->is<App::PropertyString>());
    EXPECT_STREQ(static_cast<App::PropertyString*>(text)->getValue(), "text");
    EXPECT_EQ(removed, 1);
    EXPECT_EQ(appended, 1);
    PyObjectRef pythonRemoved(
        PyObject_GetAttrString(pythonObserver.get(), "removed"));
    ASSERT_NE(pythonRemoved.get(), nullptr);
    ASSERT_EQ(PyList_Size(pythonRemoved.get()), 1);
    EXPECT_STREQ(PyUnicode_AsUTF8(PyList_GetItem(pythonRemoved.get(), 0)), "A1");
    expectSingleSpreadsheetPublication();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       createThenSetCellsReachCleanStableBoundaries)
{
    Spreadsheet::Sheet* created = nullptr;
    App::FeatureTest* dependent = nullptr;
    App::CollaborationCompatibilityMutation createMutation;
    createMutation.scope = App::CollaborationCompatibilityScope::Structural;
    const auto createResult =
        _document->collaborationService().commitCompatibilityMutation(
            std::move(createMutation), [&] {
                created = freecad_cast<Spreadsheet::Sheet*>(
                    _document->addObject("Spreadsheet::Sheet", "CreatedSheet"));
                dependent = _document->addObject<App::FeatureTest>("SheetDependent");
            });
    ASSERT_EQ(createResult.status, App::DocumentCommitStatus::Committed)
        << createResult.message;
    ASSERT_NE(created, nullptr);
    ASSERT_NE(dependent, nullptr);
    EXPECT_FALSE(_document->mustExecute());

    App::CollaborationCompatibilityMutation cellsMutation;
    cellsMutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto cellsResult =
        _document->collaborationService().commitCompatibilityMutation(
            std::move(cellsMutation), [created, dependent] {
                created->setCell("A1", "=1+2");
                created->setCell("B1", "120 mm");
                created->setAlias(App::CellAddress("B1"), "span");
                dependent->setExpression(
                    App::ObjectIdentifier(dependent->QuantityLength),
                    std::shared_ptr<App::Expression>(
                        App::Expression::parse(dependent, "CreatedSheet.span")));
            });
    ASSERT_EQ(cellsResult.status, App::DocumentCommitStatus::Committed)
        << cellsResult.message;
    auto* numeric = created->getPropertyByName("A1");
    ASSERT_NE(numeric, nullptr);
    ASSERT_TRUE(numeric->is<App::PropertyInteger>());
    EXPECT_EQ(static_cast<App::PropertyInteger*>(numeric)->getValue(), 3);
    EXPECT_NE(created->getPropertyByName("B1"), nullptr);
    EXPECT_NE(created->getPropertyByName("span"), nullptr);
    EXPECT_DOUBLE_EQ(dependent->QuantityLength.getValue(), 120.0);
    EXPECT_FALSE(_document->mustExecute());
    EXPECT_TRUE(created->isValid());
    EXPECT_TRUE(dependent->isValid());
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       recomputeFailureDiscardsTransientSchemaNotifications)
{
    const auto numericResult = commitCell("A1", "=1+2");
    ASSERT_EQ(numericResult.status, App::DocumentCommitStatus::Committed)
        << numericResult.message;
    expectSingleSpreadsheetPublication();

    int removed = 0;
    int appended = 0;
    fastsignals::scoped_connection removeConnection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getContainer() == _sheet) {
                ++removed;
            }
        });
    fastsignals::scoped_connection appendConnection =
        App::GetApplication().signalAppendDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getContainer() == _sheet) {
                ++appended;
            }
        });

    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        std::move(mutation), [this] {
            _sheet->setCell("A1", "text");
            _failure->ExceptionType.setValue(1);
        });

    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed)
        << result.message;
    EXPECT_EQ(removed, 0);
    EXPECT_EQ(appended, 0);
    EXPECT_EQ(_failure->ExceptionType.getValue(), 0);
    auto* restored = _sheet->getPropertyByName("A1");
    ASSERT_NE(restored, nullptr);
    ASSERT_TRUE(restored->is<App::PropertyInteger>());
    EXPECT_EQ(static_cast<App::PropertyInteger*>(restored)->getValue(), 3);
    const auto poll = _document->collaborationRevisions().pollPublications(_cursor);
    EXPECT_TRUE(poll.events.empty());
    EXPECT_EQ(poll.latestSequence, _cursor.afterSequence);
}

// A user typo such as a self-referencing formula makes the sheet itself fail
// the commit recompute. Rollback verification then re-executes the restored
// sheet outside the commit transaction; that must not poison the document.
TEST_F(SpreadsheetCollaborationCompatibilityTest,
       cyclicFormulaRollsBackWithoutBlockingLaterCommits)
{
    const auto cyclic = commitCell("B1", "=B1 + 1");

    EXPECT_EQ(cyclic.status, App::DocumentCommitStatus::RecomputeFailed) << cyclic.message;
    const auto* cell = _sheet->getCell(App::CellAddress("B1"));
    EXPECT_TRUE(cell == nullptr || !cell->isUsed());
    const auto poll = _document->collaborationRevisions().pollPublications(_cursor);
    EXPECT_TRUE(poll.events.empty());

    const auto next = commitCell("A1", "=1+2");
    EXPECT_EQ(next.status, App::DocumentCommitStatus::Committed) << next.message;
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       callbackFailureRestoresCellWithoutPublication)
{
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        std::move(mutation), [this] {
            _sheet->setCell("A2", "=40+2");
            throw std::runtime_error("spreadsheet callback failure");
        });

    EXPECT_EQ(result.status, App::DocumentCommitStatus::ApplyFailed)
        << result.message << "; sheet error: "
        << (_document->getErrorDescription(_sheet)
                ? _document->getErrorDescription(_sheet)
                : "<none>")
        << "; A2 cell error: "
        << (_sheet->getCell(App::CellAddress("A2"))
                ? _sheet->getCell(App::CellAddress("A2"))->getException()
                : "<no cell>");
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A2")), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("A2"), nullptr);
    const auto poll = _document->collaborationRevisions().pollPublications(_cursor);
    EXPECT_TRUE(poll.events.empty());
    EXPECT_EQ(poll.latestSequence, _cursor.afterSequence);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       crossDocumentDeferredTouchCanCloseItsDependentDuringCommitPublication)
{
    ScopedTemporaryDirectory temporary("fc_spreadsheet_collaboration_close_");
    const auto sourcePath = (temporary.path / "source.FCStd").string();
    _sheet->setCell("A1", "10 mm");
    _sheet->setAlias(App::CellAddress("A1"), "Width");
    ASSERT_TRUE(_document->recompute());
    ASSERT_TRUE(_document->saveAs(sourcePath.c_str()));

    const auto dependentName = App::GetApplication().getUniqueDocumentName(
        "spreadsheetCollaborationDependent");
    auto* dependentDocument = App::GetApplication().newDocument(
        dependentName.c_str(), "Spreadsheet collaboration dependent");
    ASSERT_NE(dependentDocument, nullptr);
    Base::ScopeGuard closeDependent([&] {
        if (App::GetApplication().getDocument(dependentName.c_str())) {
            App::GetApplication().closeDocument(dependentName.c_str());
        }
    });
    auto* dependent = dependentDocument->addObject<App::FeatureTest>("Dependent");
    ASSERT_NE(dependent, nullptr);
    const auto dependentPath = (temporary.path / "dependent.FCStd").string();
    ASSERT_TRUE(dependentDocument->saveAs(dependentPath.c_str()));
    dependent->setExpression(
        App::ObjectIdentifier(dependent->QuantityLength),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            dependent, _documentName + "#Sheet.Width")));
    ASSERT_TRUE(dependentDocument->recompute());
    ASSERT_DOUBLE_EQ(dependent->QuantityLength.getValue(), 10.0);

    bool callbackRan = false;
    fastsignals::scoped_connection touchedConnection;
    touchedConnection = dependentDocument->signalTouchedObject.connect(
        [&](const App::DocumentObject& object) {
            if (&object != dependent) {
                return;
            }
            callbackRan = true;
            touchedConnection.disconnect();
            EXPECT_TRUE(App::GetApplication().closeDocument(dependentName.c_str()));
            dependentDocument = nullptr;
            dependent = nullptr;
        });

    const auto result = commitCell("A1", "20 mm");
    EXPECT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_TRUE(callbackRan);
    EXPECT_EQ(App::GetApplication().getDocument(dependentName.c_str()), nullptr);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       failedCommitDiscardsDeferredCrossDocumentTouches)
{
    ScopedTemporaryDirectory temporary("fc_spreadsheet_collaboration_rollback_");
    const auto sourcePath = (temporary.path / "source.FCStd").string();
    _sheet->setCell("A1", "10 mm");
    _sheet->setAlias(App::CellAddress("A1"), "Width");
    ASSERT_TRUE(_document->recompute());
    ASSERT_TRUE(_document->saveAs(sourcePath.c_str()));

    const auto dependentName = App::GetApplication().getUniqueDocumentName(
        "spreadsheetCollaborationDependent");
    auto* dependentDocument = App::GetApplication().newDocument(
        dependentName.c_str(), "Spreadsheet collaboration dependent");
    ASSERT_NE(dependentDocument, nullptr);
    Base::ScopeGuard closeDependent([&] {
        if (App::GetApplication().getDocument(dependentName.c_str())) {
            App::GetApplication().closeDocument(dependentName.c_str());
        }
    });
    auto* dependent = dependentDocument->addObject<App::FeatureTest>("Dependent");
    ASSERT_NE(dependent, nullptr);
    const auto dependentPath = (temporary.path / "dependent.FCStd").string();
    ASSERT_TRUE(dependentDocument->saveAs(dependentPath.c_str()));
    dependent->setExpression(
        App::ObjectIdentifier(dependent->QuantityLength),
        std::shared_ptr<App::Expression>(App::Expression::parse(
            dependent, _documentName + "#Sheet.Width")));
    ASSERT_TRUE(dependentDocument->recompute());
    ASSERT_DOUBLE_EQ(dependent->QuantityLength.getValue(), 10.0);

    int touched = 0;
    fastsignals::scoped_connection touchedConnection =
        dependentDocument->signalTouchedObject.connect(
            [&](const App::DocumentObject& object) {
                if (&object == dependent) {
                    ++touched;
                }
            });
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        std::move(mutation), [this] {
            _sheet->setCell("A1", "20 mm");
            _failure->ExceptionType.setValue(1);
        });

    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed)
        << result.message;
    EXPECT_EQ(touched, 0);
    EXPECT_FALSE(dependent->isTouched());
    EXPECT_DOUBLE_EQ(dependent->QuantityLength.getValue(), 10.0);
    ASSERT_TRUE(App::GetApplication().closeDocument(dependentName.c_str()));
}


TEST_F(SpreadsheetCollaborationCompatibilityTest,
       ordinaryCellClearDeduplicatesNativeAlias)
{
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    ASSERT_TRUE(_document->recompute());
    auto* canonical = _sheet->getPropertyByName("A1");
    ASSERT_NE(canonical, nullptr);
    ASSERT_EQ(_sheet->getPropertyByName("NativeAlias"), canonical);
    auto* note = _sheet->addDynamicProperty("App::PropertyString", "UserNote");
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) {
                    ++removed;
                    EXPECT_EQ(removed, 1);
                    EXPECT_STREQ(property.getName(), "A1");
                    // Ordinary clear keeps its legacy cell/alias-before-notify
                    // order, including the raw cache still present at notify.
                    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
                    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), nullptr);
                    EXPECT_EQ(_sheet->getPropertyByName("A1"), canonical);
                    App::CellAddress mapped;
                    EXPECT_TRUE(_sheet->getCellAddress(canonical, mapped));
                    EXPECT_EQ(mapped, App::CellAddress("A1"));
                }
            });
    EXPECT_FALSE(_sheet->removeDynamicProperty("NativeAlias"));
    EXPECT_EQ(removed, 0);
    EXPECT_EQ(_sheet->getPropertyByName("A1"), canonical);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), canonical);
    _sheet->clear(App::CellAddress("A1"));
    EXPECT_EQ(removed, 1);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("UserNote"), note);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerRefreshesCacheBeforeDependentInOnePublicRecompute)
{
    _sheet->setCell("A1", "Amount");
    _sheet->setCell("A2", "7");
    _sheet->setCell("A3", "obsolete");
    ASSERT_TRUE(_document->recompute());
    auto* producer = makeCellClearProducer(true);
    setProducerClearAddress(producer, "A1:A3");
    auto* dependent = freecad_cast<Spreadsheet::Sheet*>(
        _document->addObject("Spreadsheet::Sheet", "Dependent"));
    ASSERT_NE(dependent, nullptr);
    auto* anchor = static_cast<App::PropertyLink*>(
        dependent->addDynamicProperty("App::PropertyLink", "ProducerAnchor"));
    anchor->setValue(producer);
    dependent->setCell("A1", "=Sheet.A2*2");
    ASSERT_TRUE(_document->recompute());
    ASSERT_EQ(static_cast<App::PropertyInteger*>(dependent->getPropertyByName("A1"))
                  ->getValue(), 14);

    int cacheCallbacks = 0;
    auto* note = _sheet->addDynamicProperty("App::PropertyString", "UserNote");
    auto* custom = _sheet->addDynamicProperty(
        "App::PropertyString", "CustomCache", nullptr, nullptr, App::Prop_NoPersist);
    fastsignals::scoped_connection connection = _sheet->cellUpdated.connect(
        [&](App::CellAddress address) {
            if (address != App::CellAddress("A2")) {
                return;
            }
            ++cacheCallbacks;
            EXPECT_TRUE(_document->hasPendingTransaction());
            EXPECT_TRUE(producer->testStatus(App::ObjectStatus::Recompute));
            // Derived refresh must not mark the target as an executing feature
            // or let synchronous native signals borrow its schema privilege.
            EXPECT_FALSE(_sheet->testStatus(App::ObjectStatus::Recompute));
            EXPECT_THROW(_sheet->removeDynamicProperty("UserNote"), Base::Exception);
            EXPECT_THROW(_sheet->removeDynamicProperty("CustomCache"), Base::Exception);
            EXPECT_THROW(_sheet->addDynamicProperty("App::PropertyString", "Borrowed",
                nullptr, nullptr, App::Prop_NoPersist), Base::Exception);
            EXPECT_THROW(custom->setStatus(App::Property::Hidden, true), Base::Exception);
            EXPECT_THROW(_sheet->clear(App::CellAddress("A1")), Base::Exception);
            EXPECT_THROW(_document->recomputeFeature(_sheet), Base::Exception);
            EXPECT_THROW(_document->recomputeFeature(producer), Base::Exception);
            EXPECT_THROW(_sheet->recomputeCells(App::Range("A1:A2")), Base::Exception);
            EXPECT_THROW(_document->recompute(), Base::Exception);
        });

    armCellClearProducer(producer);
    producer->touch();
    ASSERT_TRUE(_document->recompute()); // ONE public call; no observer repair/retry.
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        ASSERT_NE(proxy.get(), nullptr);
        PyObjectRef snapshot(PyObject_GetAttrString(proxy.get(), "derived_snapshot"));
        ASSERT_NE(snapshot.get(), nullptr);
        ASSERT_TRUE(PyTuple_Check(snapshot.get()));
        ASSERT_EQ(PyTuple_Size(snapshot.get()), 4);
        // Snapshot is taken INSIDE native producer execute, before purgeTouched,
        // producer return, coordinator continuation, or deferred observers.
        EXPECT_TRUE(PyUnicode_Check(PyTuple_GetItem(snapshot.get(), 0)));
        if (PyUnicode_Check(PyTuple_GetItem(snapshot.get(), 0))) {
            EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(snapshot.get(), 0)), "Amount");
        }
        EXPECT_TRUE(PyLong_Check(PyTuple_GetItem(snapshot.get(), 1)));
        if (PyLong_Check(PyTuple_GetItem(snapshot.get(), 1))) {
            EXPECT_EQ(PyLong_AsLong(PyTuple_GetItem(snapshot.get(), 1)), 13);
        }
        EXPECT_EQ(PyObject_IsTrue(PyTuple_GetItem(snapshot.get(), 2)), 0);
        EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(snapshot.get(), 3)), "");
        PyObjectRef errors(PyObject_GetAttrString(proxy.get(), "errors"));
        ASSERT_NE(errors.get(), nullptr);
        EXPECT_EQ(PyTuple_Size(errors.get()), 0);
        EXPECT_FALSE(PyErr_Occurred());
    }
    EXPECT_EQ(cacheCallbacks, 1);
    auto* result = freecad_cast<App::PropertyInteger*>(dependent->getPropertyByName("A1"));
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getValue(), 26);
    auto* cache = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A2"));
    ASSERT_NE(cache, nullptr);
    EXPECT_EQ(cache->getValue(), 13);
    EXPECT_EQ(_sheet->getPropertyByName("A3"), nullptr);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A3")), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("UserNote"), note);
    EXPECT_EQ(_sheet->getPropertyByName("CustomCache"), custom);
    EXPECT_EQ(_sheet->getPropertyByName("Borrowed"), nullptr);
    EXPECT_FALSE(custom->testStatus(App::Property::Hidden));
    const auto& outList = dependent->getOutList();
    EXPECT_NE(std::ranges::find(outList, _sheet), outList.end());
    const auto& inList = _sheet->getInList();
    EXPECT_NE(std::ranges::find(inList, dependent), inList.end());
    for (auto* object : {producer, static_cast<App::DocumentObject*>(_sheet),
                         static_cast<App::DocumentObject*>(dependent)}) {
        EXPECT_TRUE(object->isValid()) << _document->getErrorDescription(object);
        EXPECT_FALSE(object->isTouched());
        EXPECT_FALSE(object->isError());
    }
    EXPECT_FALSE(_document->mustExecute());
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerClearSupportsAdoptedPersistentCell)
{
    auto* adopted = _sheet->addDynamicProperty("App::PropertyInteger", "A1");
    ASSERT_NE(adopted, nullptr);
    const auto adoptedId = adopted->getID();
    const auto adoptedType = adopted->getTypeId();
    ASSERT_EQ(adoptedType, App::PropertyInteger::getClassTypeId());
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    ASSERT_TRUE(_document->recompute());
    ASSERT_EQ(_sheet->getPropertyByName("A1"), adopted);
    EXPECT_EQ(adopted->getID(), adoptedId);
    EXPECT_EQ(adopted->getTypeId(), adoptedType);
    ASSERT_EQ(adopted->getType() & App::Prop_NoPersist, 0);
    EXPECT_FALSE(adopted->testStatus(App::Property::ReadOnly));
    EXPECT_FALSE(adopted->testStatus(App::Property::Hidden));
    App::CellAddress address;
    ASSERT_TRUE(_sheet->getCellAddress(adopted, address));
    ASSERT_EQ(address, App::CellAddress("A1"));
    auto* note = _sheet->addDynamicProperty("App::PropertyString", "UserNote");
    auto* customCache = _sheet->addDynamicProperty(
        "App::PropertyString", "CustomCache", nullptr, nullptr, App::Prop_NoPersist);
    auto* producer = makeCellClearProducer();
    const auto identity = _document->collaborationObjectIdentity(*_sheet);
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    const auto structureKey = App::DocumentRevisionKey::objectStructure("Sheet");
    const auto wildcardKey = App::DocumentRevisionKey::unknownModelMutation();
    const auto structureBefore = _document->collaborationRevisions().current(structureKey);
    const auto wildcardBefore = _document->collaborationRevisions().current(wildcardKey);
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) {
                    ++removed;
                    EXPECT_STREQ(property.getName(), "A1");
                    EXPECT_EQ(property.getID(), adoptedId);
                    EXPECT_EQ(property.getTypeId(), adoptedType);
                    EXPECT_FALSE(_document->hasPendingTransaction());
                }
            });
    const auto result = commitProducer(producer);
    ASSERT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(removed, 1);
    auto* fresh = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(fresh, nullptr);
    // Public native IDs distinguish the removed lifetime from its same-name,
    // same-type replacement without relying on allocator pointer inequality.
    EXPECT_NE(fresh->getID(), adoptedId);
    EXPECT_EQ(fresh->getTypeId(), adoptedType);
    EXPECT_EQ(fresh->getValue(), 13);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("UserNote"), note);
    EXPECT_EQ(_sheet->getPropertyByName("CustomCache"), customCache);
    EXPECT_EQ(_document->collaborationObjectIdentity(*_sheet), identity);
    EXPECT_FALSE(_document->mustExecute());
    const auto poll = _document->collaborationRevisions().pollPublications(_cursor);
    ASSERT_EQ(poll.events.size(), 1U);
    EXPECT_EQ(_document->collaborationRevisions().current(structureKey), structureBefore + 1);
    EXPECT_EQ(_document->collaborationRevisions().current(wildcardKey), wildcardBefore + 1);
    const auto& changes = poll.events.front().changes;
    EXPECT_EQ(std::ranges::count_if(changes, [&](const auto& change) {
        return change.key == App::DocumentRevisionKey::objectStructure("Sheet")
            && change.stableObjectIdentity == identity;
    }), 1);
    EXPECT_EQ(std::ranges::count_if(changes, [](const auto& change) {
        return change.key == App::DocumentRevisionKey::unknownModelMutation();
    }), 1);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerCannotClearUnadoptedPersistentCell)
{
    auto* raw = _sheet->addDynamicProperty("App::PropertyInteger", "A1");
    static_cast<App::PropertyInteger*>(raw)->setValue(7);
    App::CellAddress address;
    ASSERT_FALSE(_sheet->getCellAddress(raw, address));
    auto* producer = makeCellClearProducer();
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) {
                    ++removed;
                }
            });
    const auto result = commitProducer(producer);
    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed) << result.message;
    auto* retained = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(retained->getValue(), 7);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_EQ(removed, 0);
    EXPECT_TRUE(_document->collaborationRevisions().pollPublications(_cursor).events.empty());
    // Finish the permanently denied fixture after preserving its evidence;
    // a pending producer must not affect the later healthy commit assertion.
    _document->removeObject(producer->getNameInDocument());
    bool hasError = true;
    static_cast<void>(_document->recompute({}, false, &hasError));
    ASSERT_FALSE(hasError);
    ASSERT_FALSE(_document->mustExecute());
    EXPECT_EQ(commitCell("B1", "9").status, App::DocumentCommitStatus::Committed);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerCannotClearUnadoptedNoPersistCell)
{
    auto* raw = _sheet->addDynamicProperty("App::PropertyInteger", "A1", nullptr, nullptr, App::Prop_NoPersist);
    static_cast<App::PropertyInteger*>(raw)->setValue(7);
    App::CellAddress address;
    ASSERT_FALSE(_sheet->getCellAddress(raw, address));
    auto* producer = makeCellClearProducer();
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) {
                    ++removed;
                }
            });
    const auto result = commitProducer(producer);
    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed) << result.message;
    auto* retained = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(retained->getValue(), 7);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_EQ(removed, 0);
    EXPECT_TRUE(_document->collaborationRevisions().pollPublications(_cursor).events.empty());
    // Finish the permanently denied fixture after preserving its evidence;
    // a pending producer must not affect the later healthy commit assertion.
    _document->removeObject(producer->getNameInDocument());
    bool hasError = true;
    static_cast<void>(_document->recompute({}, false, &hasError));
    ASSERT_FALSE(hasError);
    ASSERT_FALSE(_document->mustExecute());
    EXPECT_EQ(commitCell("B1", "9").status, App::DocumentCommitStatus::Committed);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       cellClearCallbacksCannotBorrowNativeRemoval)
{
    _sheet->setCell("A1", "7");
    _sheet->setCell("B1", "9");
    ASSERT_TRUE(_document->recompute());
    auto* note = _sheet->addDynamicProperty("App::PropertyString", "UserNote");
    auto* custom = _sheet->addDynamicProperty(
        "App::PropertyString", "CustomCache", nullptr, nullptr, App::Prop_NoPersist);
    auto* otherSheet = freecad_cast<Spreadsheet::Sheet*>(
        _document->addObject("Spreadsheet::Sheet", "OtherSheet"));
    ASSERT_NE(otherSheet, nullptr);
    otherSheet->setCell("A1", "21");
    const auto foreignName = App::GetApplication().getUniqueDocumentName("cellClearForeign");
    auto* foreignDocument = App::GetApplication().newDocument(foreignName.c_str());
    Base::ScopeGuard closeForeign([&] {
        App::GetApplication().closeDocument(foreignName.c_str());
    });
    auto* foreignSheet = freecad_cast<Spreadsheet::Sheet*>(
        foreignDocument->addObject("Spreadsheet::Sheet", "ForeignSheet"));
    ASSERT_NE(foreignSheet, nullptr);
    foreignSheet->setCell("A1", "22");
    ASSERT_TRUE(foreignDocument->recompute());
    auto* producer = makeCellClearProducer();
    // Sheet::onChanged emits this actual C++ signal synchronously while
    // cells.clear is finishing. Document before-change observers are deferred.
    _sheet->setCopyOrCutRanges({App::Range("A1:A1")});
    int callbacks = 0;
    fastsignals::scoped_connection connection = _sheet->rangeUpdated.connect(
        [&](const App::Range&) {
            if (callbacks != 0) {
                return;
            }
            ++callbacks;
            EXPECT_TRUE(_document->testStatus(App::Document::Recomputing));
            EXPECT_TRUE(_document->hasPendingTransaction());
            EXPECT_TRUE(producer->testStatus(App::ObjectStatus::Recompute));
            // rangeUpdated is synchronous in onChanged(Cells), after physical
            // cache removal and stored cell/alias cleanup, before regeneration.
            EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
            EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
            ASSERT_NE(_sheet->getPropertyByName("B1"), nullptr);
            ASSERT_NE(_sheet->getCell(App::CellAddress("B1")), nullptr);
            EXPECT_THROW(_sheet->clear(App::CellAddress("B1")), Base::Exception);
            EXPECT_THROW(otherSheet->clear(App::CellAddress("A1")), Base::Exception);
            EXPECT_THROW(foreignSheet->clear(App::CellAddress("A1")), Base::Exception);
            EXPECT_THROW(_sheet->clear(App::CellAddress("A1")), Base::Exception);
            EXPECT_THROW(_sheet->removeDynamicProperty("UserNote"), Base::Exception);
            EXPECT_THROW(_sheet->removeDynamicProperty("CustomCache"), Base::Exception);
            EXPECT_THROW(_sheet->addDynamicProperty("App::PropertyString", "Borrowed",
                nullptr, nullptr, App::Prop_NoPersist), Base::Exception);
            EXPECT_THROW(note->setStatus(App::Property::Hidden, true), Base::Exception);
            EXPECT_THROW(custom->setStatus(App::Property::Hidden, true), Base::Exception);
            auto* sibling = _sheet->getPropertyByName("B1");
            ASSERT_NE(sibling, nullptr);
            EXPECT_THROW(sibling->setStatus(App::Property::LockDynamic, true), Base::Exception);
        });
    const auto result = commitProducer(producer);
    ASSERT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(_sheet->getPropertyByName("UserNote"), note);
    EXPECT_EQ(_sheet->getPropertyByName("CustomCache"), custom);
    EXPECT_EQ(_sheet->getPropertyByName("Borrowed"), nullptr);
    EXPECT_FALSE(note->testStatus(App::Property::Hidden));
    EXPECT_FALSE(custom->testStatus(App::Property::Hidden));
    auto* b1 = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("B1"));
    ASSERT_NE(b1, nullptr);
    EXPECT_EQ(b1->getValue(), 9);
    EXPECT_FALSE(b1->testStatus(App::Property::LockDynamic));
    auto* otherValue = freecad_cast<App::PropertyInteger*>(otherSheet->getPropertyByName("A1"));
    auto* foreignValue = freecad_cast<App::PropertyInteger*>(foreignSheet->getPropertyByName("A1"));
    ASSERT_NE(otherValue, nullptr);
    ASSERT_NE(foreignValue, nullptr);
    EXPECT_EQ(otherValue->getValue(), 21);
    EXPECT_EQ(foreignValue->getValue(), 22);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerClearRollbackRestoresAliasAndDependencies)
{
    _sheet->setCell("A1", "=1+6");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    _sheet->setCell("B1", "=A1*2");
    ASSERT_TRUE(_document->recompute());
    const auto expression = _sheet->getCell(App::CellAddress("A1"))->getExpression()->toString();
    auto* producer = makeCellClearProducer();
    _failure->Source1.setValue(producer);
    ASSERT_TRUE(_document->recompute());
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    int appended = 0;
    fastsignals::scoped_connection removeConnection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) { ++removed; }
            });
    fastsignals::scoped_connection appendConnection =
        App::GetApplication().signalAppendDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) { ++appended; }
            });
    const auto result = commitProducer(producer, true);
    EXPECT_EQ(result.status, App::DocumentCommitStatus::RecomputeFailed) << result.message;
    auto* restored = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->getValue(), 7);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), restored);
    ASSERT_NE(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1"))->getExpression()->toString(), expression);
    EXPECT_EQ(removed, 0);
    EXPECT_EQ(appended, 0);
    EXPECT_TRUE(_document->collaborationRevisions().pollPublications(_cursor).events.empty());
    EXPECT_EQ(commitCell("A1", "8").status, App::DocumentCommitStatus::Committed);
    auto* dependent = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("B1"));
    ASSERT_NE(dependent, nullptr);
    EXPECT_EQ(dependent->getValue(), 16);
}


TEST_F(SpreadsheetCollaborationCompatibilityTest,
       cellClearPreflightRetainsLockedCellAndAlias)
{
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    ASSERT_TRUE(_document->recompute());
    auto* producer = makeCellClearProducer();
    auto* property = _sheet->getPropertyByName("A1");
    ASSERT_NE(property, nullptr);
    property->setStatus(App::Property::LockDynamic, true);
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& prop) {
                if (prop.getContainer() == _sheet) { ++removed; }
            });
    const auto denied = commitProducer(producer);
    EXPECT_EQ(denied.status, App::DocumentCommitStatus::RecomputeFailed) << denied.message;
    expectProducerErrorSnapshot(producer, "7", true, "NativeAlias", 7);
    auto* retained = _sheet->getPropertyByName("A1");
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), retained);
    EXPECT_TRUE(retained->testStatus(App::Property::LockDynamic));
    App::CellAddress mapped;
    EXPECT_TRUE(_sheet->getCellAddress(retained, mapped));
    EXPECT_EQ(mapped, App::CellAddress("A1"));
    EXPECT_EQ(removed, 0);
    EXPECT_TRUE(_document->collaborationRevisions().pollPublications(_cursor).events.empty());
    retained->setStatus(App::Property::LockDynamic, false);
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    const auto healthy = commitProducer(producer);
    ASSERT_EQ(healthy.status, App::DocumentCommitStatus::Committed) << healthy.message;
    EXPECT_EQ(removed, 1);
    auto* fresh = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(fresh, nullptr);
    EXPECT_EQ(fresh->getValue(), 13);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), nullptr);
    expectSingleSpreadsheetPublication();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       readOnlyCellClearFailsBeforeInputOrSchemaMutation)
{
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    ASSERT_TRUE(_document->recompute());
    auto* property = _sheet->getPropertyByName("A1");
    App::beginCollaborationReadOnlyMutationTarget(*_document);
    Base::ScopeGuard end([&] { App::endCollaborationReadOnlyMutationTarget(*_document); });
    EXPECT_THROW(_sheet->clear(App::CellAddress("A1")), Base::Exception);
    EXPECT_EQ(_sheet->getPropertyByName("A1"), property);
    EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), property);
    ASSERT_NE(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_TRUE(_sheet->getCell(App::CellAddress("A1"))->isUsed());
}


TEST_F(SpreadsheetCollaborationCompatibilityTest,
       stableReadCellClearCannotAcquireRecomputeAuthority)
{
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    ASSERT_TRUE(_document->recompute());
    auto* property = _sheet->getPropertyByName("A1");
    App::Internal::DocumentStructuralCompatibilityTestAccess::withStableRead(*_document, [&] {
        EXPECT_THROW(_sheet->clear(App::CellAddress("A1")), Base::Exception);
        EXPECT_EQ(_sheet->getPropertyByName("A1"), property);
        EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), property);
        ASSERT_NE(_sheet->getCell(App::CellAddress("A1")), nullptr);
        EXPECT_TRUE(_sheet->getCell(App::CellAddress("A1"))->isUsed());
    });
    EXPECT_NO_THROW(_sheet->clear(App::CellAddress("A1")));
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       cellClearRejectsRenamedCacheWithWrongAddressMapping)
{
    _sheet->setCell("A1", "7");
    ASSERT_TRUE(_document->recompute());
    auto* producer = makeCellClearProducer();
    auto* property = _sheet->getPropertyByName("A1");
    ASSERT_TRUE(_sheet->renameDynamicProperty(property, "B1"));
    App::CellAddress mapped;
    ASSERT_TRUE(_sheet->getCellAddress(property, mapped));
    ASSERT_EQ(mapped, App::CellAddress("A1"));
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& prop) {
                if (prop.getContainer() == _sheet) { ++removed; }
            });
    for (const char* address : {"A1", "B1"}) {
        setProducerClearAddress(producer, address);
        const auto denied = commitProducer(producer);
        EXPECT_EQ(denied.status, App::DocumentCommitStatus::RecomputeFailed) << denied.message;
        expectProducerErrorSnapshot(producer, "7", false, nullptr, 7, true);
        auto* retained = _sheet->getPropertyByName("B1");
        ASSERT_NE(retained, nullptr);
        EXPECT_EQ(static_cast<App::PropertyInteger*>(retained)->getValue(), 7);
        ASSERT_TRUE(_sheet->getCellAddress(retained, mapped));
        EXPECT_EQ(mapped, App::CellAddress("A1"));
        ASSERT_NE(_sheet->getCell(App::CellAddress("A1")), nullptr);
        EXPECT_TRUE(_sheet->getCell(App::CellAddress("A1"))->isUsed());
        EXPECT_EQ(removed, 0);
        EXPECT_TRUE(_document->collaborationRevisions().pollPublications(_cursor).events.empty());
    }
    property = _sheet->getPropertyByName("B1");
    ASSERT_TRUE(_sheet->renameDynamicProperty(property, "A1"));
    setProducerClearAddress(producer, "A1");
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    const auto healthy = commitProducer(producer);
    ASSERT_EQ(healthy.status, App::DocumentCommitStatus::Committed) << healthy.message;
    EXPECT_EQ(removed, 1);
    expectSingleSpreadsheetPublication();
}


TEST_F(SpreadsheetCollaborationCompatibilityTest,
       nativeExecuteClearsDirtyMissingCellWithoutNestedSchemaScope)
{
    _sheet->setCell("A1", "7");
    ASSERT_TRUE(_document->recompute());
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    int removed = 0;
    fastsignals::scoped_connection connection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() == _sheet) {
                    ++removed;
                    EXPECT_STREQ(property.getName(), "A1");
                }
            });
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        std::move(mutation), [this] {
            // Delete the stored cell through its native property. Its cache
            // survives until execute -> updateProperty -> Sheet::clear.
            _sheet->getCells()->clear(App::CellAddress("A1"));
            ASSERT_NE(_sheet->getPropertyByName("A1"), nullptr);
        });
    ASSERT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(removed, 1);
    EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
    EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_FALSE(_document->mustExecute());
    expectSingleSpreadsheetPublication();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       nativeExecuteCallbacksCannotBorrowCellClearAuthority)
{
    _sheet->setCell("A1", "7");
    _sheet->setAlias(App::CellAddress("A1"), "NativeAlias");
    _sheet->setCell("B1", "9");
    _sheet->setCell("C1", "10");
    ASSERT_TRUE(_document->recompute());
    auto* custom = _sheet->addDynamicProperty(
        "App::PropertyString", "CustomCache", nullptr, nullptr, App::Prop_NoPersist);
    auto* sibling = _sheet->getPropertyByName("B1");
    ASSERT_NE(sibling, nullptr);
    _cursor = _document->collaborationRevisions().pollPublications(_cursor).nextCursor;
    bool clearing = false;
    int executeCallbacks = 0;
    int clearCallbacks = 0;
    int removed = 0;
    int appended = 0;
    fastsignals::scoped_connection removeConnection =
        App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& prop) {
                if (prop.getContainer() == _sheet) {
                    ++removed;
                    EXPECT_STREQ(prop.getName(), "A1");
                }
            });
    fastsignals::scoped_connection appendConnection =
        App::GetApplication().signalAppendDynamicProperty.connect(
            [&](const App::Property& prop) {
                if (prop.getContainer() == _sheet) { ++appended; }
            });
    fastsignals::scoped_connection rangeConnection = _sheet->rangeUpdated.connect(
        [&](const App::Range&) {
            // setCopyOrCutRanges also emits; only observe actual clear cleanup.
            if (!clearing || clearCallbacks != 0) { return; }
            ++clearCallbacks;
            EXPECT_TRUE(_document->testStatus(App::Document::Recomputing));
            EXPECT_TRUE(_document->hasPendingTransaction());
            EXPECT_TRUE(_sheet->testStatus(App::ObjectStatus::Recompute));
            EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
            EXPECT_EQ(_sheet->getPropertyByName("NativeAlias"), nullptr);
            EXPECT_EQ(_sheet->getCell(App::CellAddress("A1")), nullptr);
            EXPECT_EQ(_sheet->getPropertyByName("B1"), sibling);
            EXPECT_THROW(_sheet->removeDynamicProperty("CustomCache"), Base::Exception);
            EXPECT_THROW(_sheet->removeDynamicProperty("B1"), Base::Exception);
            EXPECT_THROW(_sheet->addDynamicProperty("App::PropertyString", "Borrowed",
                nullptr, nullptr, App::Prop_NoPersist), Base::Exception);
            EXPECT_THROW(custom->setStatus(App::Property::Hidden, true), Base::Exception);
            EXPECT_THROW(sibling->setStatus(App::Property::LockDynamic, true), Base::Exception);
            EXPECT_THROW(_sheet->clear(App::CellAddress("B1")), Base::Exception);
            EXPECT_THROW(_sheet->clear(App::CellAddress("A1")), Base::Exception);
        });
    fastsignals::scoped_connection cellConnection = _sheet->cellUpdated.connect(
        [&](App::CellAddress address) {
            // updateProperty emits cellUpdated inside Sheet::execute's existing
            // schema scope. Nonempty setCell in apply does not emit this signal.
            if (address != App::CellAddress("C1") || executeCallbacks != 0) { return; }
            ++executeCallbacks;
            EXPECT_TRUE(_document->testStatus(App::Document::Recomputing));
            EXPECT_TRUE(_sheet->testStatus(App::ObjectStatus::Recompute));
            auto* c1 = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("C1"));
            ASSERT_NE(c1, nullptr);
            EXPECT_EQ(c1->getValue(), 11);
            _sheet->setCopyOrCutRanges({App::Range("A1:A1")});
            clearing = true;
            Base::ScopeGuard finish([&] { clearing = false; });
            _sheet->clear(App::CellAddress("A1"));
            clearing = false;
            // The callback dirties A1 after execute took its dirty-set snapshot.
            // Native recomputeCells now reaches updateProperty -> clear for this
            // missing cell within the same execute, without another schema scope.
            _sheet->recomputeCells(App::Range("A1:A1"));
        });
    const auto sheetKey = App::DocumentRevisionKey::objectStructure(_sheet->getNameInDocument());
    const auto documentKey = App::DocumentRevisionKey::documentStructure();
    const auto sheetRevision = _document->collaborationRevisions().current(sheetKey);
    const auto documentRevision = _document->collaborationRevisions().current(documentKey);
    const auto result = commitCell("C1", "11");
    ASSERT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    EXPECT_EQ(executeCallbacks, 1);
    EXPECT_EQ(clearCallbacks, 1);
    EXPECT_EQ(removed, 1);
    EXPECT_EQ(appended, 0);
    EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("Borrowed"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("CustomCache"), custom);
    EXPECT_FALSE(custom->testStatus(App::Property::Hidden));
    EXPECT_EQ(_sheet->getPropertyByName("B1"), sibling);
    EXPECT_FALSE(sibling->testStatus(App::Property::LockDynamic));
    EXPECT_EQ(static_cast<App::PropertyInteger*>(sibling)->getValue(), 9);
    EXPECT_FALSE(_document->mustExecute());
    // PropertySheet's native link effects add DocumentStructure for this graph.
    expectSingleSpreadsheetPublication(true);
    EXPECT_EQ(_document->collaborationRevisions().current(sheetKey), sheetRevision + 1);
    EXPECT_EQ(_document->collaborationRevisions().current(documentKey), documentRevision + 1);
}

}  // namespace

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerCacheAdmissionIgnoresForeignXLinkOwner)
{
    ScopedTemporaryDirectory files("spreadsheet-xlink-admission-");
    const auto localPath = (files.path / "local.FCStd").string();
    const auto foreignPath = (files.path / "foreign.FCStd").string();
    _sheet->setCell("A1", "7");
    ASSERT_TRUE(_document->recompute());
    ASSERT_TRUE(_document->saveAs(localPath.c_str()));

    const auto foreignName =
        App::GetApplication().getUniqueDocumentName("spreadsheetForeignProducer");
    auto* foreign = App::GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { App::GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignOwner = foreign->addObject<App::DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    auto* foreignLink = dynamic_cast<App::PropertyXLink*>(
        foreignOwner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(foreignLink, nullptr);
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    ASSERT_NO_THROW(foreignLink->setValue(_sheet));
    // Insert the foreign backlink first, before the executing local producer.
    auto* producer = makeCellClearProducer(true, true);
    useLiteralDerivedInput(producer);
    cacheForeignReads.store(0);
    cacheLocalReads.store(0);
    cacheForeignProbe.store(foreignOwner);
    cacheLocalProbe.store(producer);
    Base::ScopeGuard resetHook([&] {
        App::Internal::documentObjectGetDocumentTestHook().store(nullptr);
        cacheForeignProbe.store(nullptr);
        cacheLocalProbe.store(nullptr);
    });
    {
        Base::PyGILStateLocker gil;
        PyObjectRef object(producer->getPyObject());
        PyObjectRef proxy(PyObject_GetAttrString(object.get(), "Proxy"));
        ASSERT_NE(proxy.get(), nullptr);
        PyObjectRef before(PyCFunction_New(&beginCacheProbeMethod, nullptr));
        PyObjectRef after(PyCFunction_New(&endCacheProbeMethod, nullptr));
        ASSERT_NE(before.get(), nullptr);
        ASSERT_NE(after.get(), nullptr);
        ASSERT_EQ(PyObject_SetAttrString(proxy.get(), "before_recompute", before.get()), 0);
        ASSERT_EQ(PyObject_SetAttrString(proxy.get(), "after_recompute", after.get()), 0);
    }
    armCellClearProducer(producer);
    producer->touch();
    bool hasError = false;
    static_cast<void>(_document->recompute({}, false, &hasError));
    EXPECT_FALSE(hasError);
    EXPECT_GT(cacheLocalReads.load(), 0U);
    EXPECT_EQ(cacheForeignReads.load(), 0U);
    auto* value = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A2"));
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->getValue(), 13);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerDerivedReuseRejectsUnadoptedPersistentCell)
{
    expectUnadoptedDerivedReuseDenied(0, 17);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerDerivedReuseRejectsUnadoptedNoPersistCell)
{
    expectUnadoptedDerivedReuseDenied(App::Prop_NoPersist, 101);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerDerivedReuseRefreshesAdoptedPersistentCell)
{
    expectAdoptedDerivedReuseRefreshes(true);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       linkedProducerDerivedReuseRefreshesNativeCell)
{
    expectAdoptedDerivedReuseRefreshes(false);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, cellClearRetiresAddressMapping)
{
    _sheet->setCell("A1", "40");
    ASSERT_TRUE(_document->recompute());
    const auto* cache = _sheet->getPropertyByName("A1");
    ASSERT_NE(cache, nullptr);
    App::CellAddress address;
    ASSERT_TRUE(_sheet->getCellAddress(cache, address));
    _sheet->clear(App::CellAddress("A1"));
    EXPECT_FALSE(_sheet->getCellAddress(cache, address));
    EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, clearReplaceCellUndoRedoKeepsAddressMapping)
{
    _sheet->setCell("A1", "40");
    ASSERT_TRUE(_document->recompute());

    _document->openTransaction("Clear and replace cell");
    _sheet->clear(App::CellAddress("A1"));
    _sheet->setCell("A1", "72");
    _document->commitTransaction();
    ASSERT_TRUE(_document->recompute());

    const auto expectValue = [this](long expected) {
        auto* property = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
        ASSERT_NE(property, nullptr);
        EXPECT_EQ(property->getValue(), expected);
        App::CellAddress address;
        ASSERT_TRUE(_sheet->getCellAddress(property, address));
        EXPECT_EQ(address, App::CellAddress("A1"));
    };
    expectValue(72);
    ASSERT_TRUE(_document->undo());
    ASSERT_TRUE(_document->recompute());
    expectValue(40);
    ASSERT_TRUE(_document->redo());
    ASSERT_TRUE(_document->recompute());
    expectValue(72);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, lockedCellClearRetainsAddressMapping)
{
    _sheet->setCell("A1", "40");
    ASSERT_TRUE(_document->recompute());
    auto* property = _sheet->getPropertyByName("A1");
    ASSERT_NE(property, nullptr);
    property->setStatus(App::Property::LockDynamic, true);
    _sheet->clear(App::CellAddress("A1"));
    EXPECT_EQ(_sheet->getPropertyByName("A1"), property);
    App::CellAddress address;
    EXPECT_TRUE(_sheet->getCellAddress(property, address));
    EXPECT_EQ(address, App::CellAddress("A1"));
    property->setStatus(App::Property::LockDynamic, false);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, lockedCellTypeChangeRetainsAddressMapping)
{
    _sheet->setCell("A1", "40");
    ASSERT_TRUE(_document->recompute());
    auto* property = freecad_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"));
    ASSERT_NE(property, nullptr);
    const App::CellAddress cell("A1");
    App::CellAddress address;
    ASSERT_TRUE(_sheet->getCellAddress(property, address));
    ASSERT_EQ(address, cell);

    property->setStatus(App::Property::LockDynamic, true);
    _sheet->setCell("A1", "text");
    _document->recompute();
    EXPECT_EQ(_sheet->getPropertyByName("A1"), property);
    EXPECT_TRUE(_sheet->getCellAddress(property, address));
    EXPECT_EQ(address, cell);
    property->setStatus(App::Property::LockDynamic, false);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, cellHistoryRetiresAddressMapping)
{
    App::CollaborationCompatibilityMutation mutation;
    mutation.scope = App::CollaborationCompatibilityScope::UnknownModel;
    const auto result = _document->collaborationService().commitCompatibilityMutation(
        std::move(mutation), [this] {
            _sheet->setCell("A1", "40");
            _sheet->setAlias(App::CellAddress("A1"), "Len");
            _sheet->setCell("A2", "8");
            _sheet->setAlias(App::CellAddress("A2"), "PadH");
            _sheet->setCell("A3", "5 deg");
            _sheet->setAlias(App::CellAddress("A3"), "BadAngle");
        });
    ASSERT_EQ(result.status, App::DocumentCommitStatus::Committed) << result.message;
    for (int cycle = 0; cycle < 2; ++cycle) {
        const auto* cache = _sheet->getPropertyByName("A1");
        ASSERT_NE(cache, nullptr);
        App::CellAddress address;
        ASSERT_TRUE(_sheet->getCellAddress(cache, address));
        ASSERT_TRUE(_document->undo());
        ASSERT_FALSE(_sheet->getCellAddress(cache, address));
        ASSERT_TRUE(_document->recompute());
        EXPECT_EQ(_sheet->getPropertyByName("A1"), nullptr);
        EXPECT_TRUE(_sheet->isValid()) << _sheet->getStatusString();
        for (const auto* name : {"A1", "A2", "A3"}) {
            EXPECT_EQ(_sheet->getCell(App::CellAddress(name)), nullptr);
        }
        ASSERT_TRUE(_document->redo());
        ASSERT_TRUE(_document->recompute());
        EXPECT_TRUE(_sheet->isValid()) << _sheet->getStatusString();
        ASSERT_NE(_sheet->getPropertyByName("A1"), nullptr);
        ASSERT_NE(_sheet->getPropertyByName("A2"), nullptr);
        EXPECT_EQ(static_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A1"))->getValue(), 40);
        EXPECT_EQ(static_cast<App::PropertyInteger*>(_sheet->getPropertyByName("A2"))->getValue(), 8);
        for (const auto& [name, alias] : {std::pair {"A1", "Len"},
                                        std::pair {"A2", "PadH"},
                                        std::pair {"A3", "BadAngle"}}) {
            const auto* cell = _sheet->getCell(App::CellAddress(name));
            ASSERT_NE(cell, nullptr);
            std::string actual;
            ASSERT_TRUE(cell->getAlias(actual));
            EXPECT_EQ(actual, alias);
        }
    }
}

TEST_F(SpreadsheetCollaborationCompatibilityTest,
       PythonRangeSetHoldsWriterFenceAcrossCommandEffects)
{
    _failure->Integer.setValue(1);
    const auto key = App::DocumentRevisionKey::objectProperty("Failure", "Integer");
    auto handle = _document->executionHandle();
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Edit;
    command.document = handle.identity();
    command.expectedRevisions = _document->collaborationRevisions().capture({key});
    command.edit = App::DocumentCommandEditPayload {};
    command.edit->operationId = "spreadsheet-range-writer";
    App::DocumentCommandPropertyValue value;
    value.stableObjectIdentity = _document->collaborationObjectIdentity(*_failure);
    value.propertyName = "Integer";
    value.copiedValue = dumpIntegerCommandValue(7);
    command.edit->propertyValues.push_back(std::move(value));

    bool accepted = false;
    bool terminal = false;
    std::string waitFailure;
    App::DocumentCommandSnapshot snapshot;
    std::atomic<bool> handled {false};
    fastsignals::scoped_connection connection = _sheet->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (property.getName() == nullptr || std::strcmp(property.getName(), "cells") != 0
                || handled.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            const auto outcome = handle.trySubmit(std::move(command));
            accepted = outcome.accepted();
            if (!accepted) {
                return;
            }
            App::DocumentCommandHandle commandHandle(outcome.commandId, handle.identity());
            auto* lane = _document->executionLane();
            if (!lane) {
                waitFailure = "document has no execution lane";
                return;
            }
            try {
                auto settled = lane->postToOwnerWhenIdle([] {});
                if (settled.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
                    != std::future_status::ready) {
                    waitFailure = "timed out waiting for the accepted command to become terminal";
                    return;
                }
            }
            catch (const App::DocumentWouldBlock& error) {
                waitFailure = std::string("could not post idle work to the execution lane: ")
                    + error.what();
                return;
            }
            snapshot = commandHandle.status();
            terminal = snapshot.terminal();
        });
    Base::PyGILStateLocker gil;
    PyObjectRef sheet(_sheet->getPyObject());
    ASSERT_NE(sheet.get(), nullptr);
    PyObjectRef result(PyObject_CallMethod(sheet.get(), "set", "ss", "A1:B1", "5"));
    ASSERT_NE(result.get(), nullptr);
    connection.disconnect();

    EXPECT_TRUE(accepted);
    ASSERT_TRUE(waitFailure.empty()) << waitFailure;
    EXPECT_TRUE(terminal);
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Failed) << snapshot.diagnostic;
    EXPECT_NE(snapshot.diagnostic.find("writer"), std::string::npos) << snapshot.diagnostic;
    EXPECT_EQ(_failure->Integer.getValue(), 1);
    EXPECT_NE(_sheet->getCell(App::CellAddress("A1")), nullptr);
    EXPECT_NE(_sheet->getCell(App::CellAddress("B1")), nullptr);

    _sheet->setCell("C1", "1");
    _sheet->setAlias(App::CellAddress("C1"), "AliasTarget");
    PyObjectRef aliasResult(PyObject_CallMethod(sheet.get(), "set", "ss", "AliasTarget", "9"));
    ASSERT_NE(aliasResult.get(), nullptr);
    EXPECT_NE(_sheet->getCell(App::CellAddress("C1")), nullptr);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansCoverInsertColumns)
{
    seedSheet();
    expectWriterSpanBeforeNestedSetters([&] { _sheet->insertColumns(0, 1); });
    EXPECT_EQ(cellText("A1"), "");
    EXPECT_EQ(cellText("B1"), "7");
    EXPECT_EQ(cellAlias("B1"), "Amount");
    EXPECT_EQ(_sheet->getColumnWidth(1), 120);
    EXPECT_EQ(_sheet->getRowHeight(0), 44);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansCoverRemoveColumns)
{
    _sheet->setCell("A1", "7");
    _sheet->setCell("A2", "8");
    _sheet->setAlias(App::CellAddress("A1"), "FirstAlias");
    _sheet->setAlias(App::CellAddress("A2"), "SecondAlias");
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "FirstAlias"), nullptr);
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "SecondAlias"), nullptr);
    _sheet->setColumnWidth(0, 120);
    _sheet->setRowHeight(0, 44);
    expectWriterSpanAtSecondDynamicPropertyRemoval("FirstAlias", "SecondAlias", [&] {
        _sheet->removeColumns(0, 1);
    });
    EXPECT_EQ(_sheet->getPropertyByName("FirstAlias"), nullptr);
    EXPECT_EQ(_sheet->getPropertyByName("SecondAlias"), nullptr);
    EXPECT_EQ(cellText("A1"), "");
    EXPECT_EQ(cellText("A2"), "");
    EXPECT_EQ(cellAlias("A1"), "");
    EXPECT_EQ(cellAlias("A2"), "");
    EXPECT_TRUE(_sheet->getColumnWidths().empty());
    EXPECT_EQ(_sheet->getRowHeight(0), 44);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansCoverInsertRows)
{
    seedSheet();
    expectWriterSpanBeforeNestedSetters([&] { _sheet->insertRows(0, 1); });
    EXPECT_EQ(cellText("A1"), "");
    EXPECT_EQ(cellText("A2"), "7");
    EXPECT_EQ(cellAlias("A2"), "Amount");
    EXPECT_EQ(_sheet->getColumnWidth(0), 120);
    EXPECT_EQ(_sheet->getRowHeight(1), 44);
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansCoverRemoveRows)
{
    seedSheet();
    expectWriterSpanBeforeNestedSetters([&] { _sheet->removeRows(0, 1); });
    EXPECT_EQ(cellText("A1"), "");
    EXPECT_EQ(cellAlias("A1"), "");
    EXPECT_EQ(_sheet->getColumnWidth(0), 120);
    EXPECT_TRUE(_sheet->getRowHeights().empty());
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansReenterWithinCommand)
{
    seedSheet();
    App::Internal::DocumentExecutionLaneTestAccess::withWriterExclusion(*_document, [&] {
        EXPECT_NO_THROW(_sheet->insertColumns(0, 1));
        EXPECT_NO_THROW(_sheet->insertRows(0, 1));
        EXPECT_NO_THROW(_sheet->removeRows(0, 1));
        EXPECT_NO_THROW(_sheet->removeColumns(0, 1));
        EXPECT_EQ(cellText("A1"), "7");
        EXPECT_EQ(cellAlias("A1"), "Amount");
        EXPECT_EQ(_sheet->getColumnWidth(0), 120);
        EXPECT_EQ(_sheet->getRowHeight(0), 44);
    });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesInsertColumns)
{
    expectWriterExclusionRefused([&] { _sheet->insertColumns(0, 1); });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesRemoveColumns)
{
    expectWriterExclusionRefused([&] { _sheet->removeColumns(0, 1); });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesInsertRows)
{
    expectWriterExclusionRefused([&] { _sheet->insertRows(0, 1); });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesRemoveRows)
{
    expectWriterExclusionRefused([&] { _sheet->removeRows(0, 1); });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandRefusedBetweenClearAllChanges)
{
    seedRefusalSheet();
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "A1"), nullptr);
    FailureIntegerCommandProbe probe(*_document, *_failure);
    bool probed = false;
    fastsignals::scoped_connection connection
        = App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() != _sheet || property.getName() == nullptr
                    || std::strcmp(property.getName(), "A1") != 0 || probed) {
                    return;
                }
                probed = true;
                probe.submit();
            }
        );
    _sheet->clearAll();
    connection.disconnect();
    ASSERT_TRUE(probed);
    probe.expectWriterRefused();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandRefusedBetweenRemoveColumnsChanges)
{
    _sheet->setCell("A1", "7");
    _sheet->setCell("A2", "8");
    _sheet->setAlias(App::CellAddress("A1"), "FirstAlias");
    _sheet->setAlias(App::CellAddress("A2"), "SecondAlias");
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "FirstAlias"), nullptr);
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "SecondAlias"), nullptr);
    FailureIntegerCommandProbe probe(*_document, *_failure);
    bool probed = false;
    bool firstGone = false;
    fastsignals::scoped_connection connection
        = App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() != _sheet || property.getName() == nullptr
                    || std::strcmp(property.getName(), "SecondAlias") != 0 || probed) {
                    return;
                }
                probed = true;
                firstGone = _sheet->getDynamicPropertyByName("FirstAlias") == nullptr;
                probe.submit();
            }
        );
    _sheet->removeColumns(0, 1);
    connection.disconnect();
    ASSERT_TRUE(probed);
    EXPECT_TRUE(firstGone);
    probe.expectWriterRefused();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandRefusedBetweenImportFromFileChanges)
{
    ScopedTemporaryDirectory directory("spreadsheetImportWriter");
    const auto file = directory.path / "input.tsv";
    {
        std::ofstream out(file);
        out << "1\t2\n";
    }
    _sheet->setCell("A1", "7");
    _sheet->setCell("A2", "8");
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "A1"), nullptr);
    ASSERT_NE(_sheet->addDynamicProperty("App::PropertyString", "A2"), nullptr);
    FailureIntegerCommandProbe probe(*_document, *_failure);
    bool probed = false;
    bool firstGone = false;
    fastsignals::scoped_connection connection
        = App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& property) {
                if (property.getContainer() != _sheet || property.getName() == nullptr
                    || std::strcmp(property.getName(), "A2") != 0 || probed) {
                    return;
                }
                probed = true;
                firstGone = _sheet->getDynamicPropertyByName("A1") == nullptr;
                probe.submit();
            }
        );
    EXPECT_TRUE(_sheet->importFromFile(file.string(), '\t', '"', '\\'));
    connection.disconnect();
    ASSERT_TRUE(probed);
    EXPECT_TRUE(firstGone);
    probe.expectWriterRefused();
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesClearAll)
{
    expectWriterExclusionRefusedPreservingState([&] { _sheet->clearAll(); });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesImportFromFile)
{
    ScopedTemporaryDirectory directory("spreadsheetImportRefusal");
    const auto file = directory.path / "input.tsv";
    {
        std::ofstream out(file);
        out << "1\t2\n";
    }
    expectWriterExclusionRefusedPreservingState([&] {
        if (!_sheet->importFromFile(file.string(), '\t', '"', '\\')) {
            throw std::runtime_error("importFromFile returned false");
        }
    });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesMergeCells)
{
    expectWriterExclusionRefusedPreservingState(
        [&] { _sheet->mergeCells(App::Range("A1:B1")); }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesSplitCell)
{
    expectWriterExclusionRefusedPreservingState(
        [&] { _sheet->splitCell(App::CellAddress("A1")); },
        [&] {
            if (!_sheet->mergeCells(App::Range("A1:B1"))) {
                throw std::runtime_error("failed to merge setup cells");
            }
        }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesClear)
{
    expectWriterExclusionRefusedPreservingState(
        [&] { _sheet->clear(App::CellAddress("A1")); }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesSetAlias)
{
    expectWriterExclusionRefusedPreservingState(
        [&] { _sheet->setAlias(App::CellAddress("B1"), "Renamed"); }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesSetSpans)
{
    expectWriterExclusionRefusedPreservingState(
        [&] { _sheet->setSpans(App::CellAddress("A1"), 2, 2); }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesRangeOperations)
{
    seedRefusalSheet();
    const std::string before = snapshotSheetState();
    App::Internal::DocumentExecutionLaneTestAccess::withWriterExclusion(*_document, [&] {
        const std::vector<std::function<void()>> operations = {
            [&] {
                _sheet->setAlignment(
                    App::Range("A1:B1"),
                    Spreadsheet::Cell::ALIGNMENT_RIGHT
                );
            },
            [&] {
                _sheet->setStyle(App::Range("A1:B1"), std::set<std::string> {"bold"});
            },
            [&] {
                _sheet->setForeground(App::Range("A1:B1"), Base::Color(1, 0, 0, 1));
            },
            [&] {
                _sheet->setBackground(App::Range("A1:B1"), Base::Color(0, 1, 0, 1));
            },
            [&] { _sheet->setDisplayUnit(App::Range("A1:B1"), "mm"); },
            [&] { _sheet->setComputedUnit(App::Range("A1:B1"), Base::Unit::Length); },
        };
        for (const auto& operation : operations) {
            bool threw = false;
            std::thread([&] {
                try {
                    operation();
                }
                catch (...) {
                    threw = true;
                }
            }).join();
            EXPECT_TRUE(threw);
        }
        EXPECT_EQ(snapshotSheetState(), before);
    });
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterCommandExclusionRefusesPasteCells)
{
    std::string copied;
    expectWriterExclusionRefusedPreservingState(
        [&] {
            Base::StringIStreambuf buffer(copied);
            std::istream in(nullptr);
            in.rdbuf(&buffer);
            Base::XMLReader reader("<memory>", in);
            _sheet->getCells()->pasteCells(reader, App::Range("C1"));
        },
        [&] {
            Base::StringWriter writer;
            _sheet->getCells()->copyCells(writer, {App::Range("A1")});
            copied = writer.getString();
        }
    );
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, PythonRangeOperationsHoldOneWriterSpan)
{
    seedSheet();
    _sheet->setCell("B1", "8");
    Base::PyGILStateLocker gil;
    PyObjectRef sheet(_sheet->getPyObject());
    ASSERT_NE(sheet.get(), nullptr);

    expectWriterSpanBeforeNestedSetters([&] {
        PyObjectRef result(
            PyObject_CallMethod(sheet.get(), "setStyle", "sss", "A1:B1", "bold", "add")
        );
        if (!result.get()) {
            PyErr_Print();
            throw std::runtime_error("setStyle failed");
        }
    });
    expectWriterSpanBeforeNestedSetters([&] {
        PyObjectRef result(
            PyObject_CallMethod(sheet.get(), "setAlignment", "sss", "A1:B1", "right", "keep")
        );
        if (!result.get()) {
            PyErr_Print();
            throw std::runtime_error("setAlignment failed");
        }
    });
    expectWriterSpanBeforeNestedSetters([&] {
        PyObjectRef result(PyObject_CallMethod(sheet.get(), "clearForeground", "s", "A1:B1"));
        if (!result.get()) {
            PyErr_Print();
            throw std::runtime_error("clearForeground failed");
        }
    });
    expectWriterSpanBeforeNestedSetters([&] {
        PyObjectRef result(PyObject_CallMethod(sheet.get(), "clearBackground", "s", "A1:B1"));
        if (!result.get()) {
            PyErr_Print();
            throw std::runtime_error("clearBackground failed");
        }
    });
    expectWriterSpanBeforeNestedSetters([&] {
        PyObjectRef result(PyObject_CallMethod(sheet.get(), "clear", "s", "A1:B1"));
        if (!result.get()) {
            PyErr_Print();
            throw std::runtime_error("clear failed");
        }
    });
    EXPECT_EQ(cellText("A1"), "");
    EXPECT_EQ(cellText("B1"), "");
}

TEST_F(SpreadsheetCollaborationCompatibilityTest, WriterSpansReenterWithinCommandForNewWriters)
{
    seedSheet();
    _sheet->setCell("B1", "8");
    ScopedTemporaryDirectory directory("spreadsheetReenterWriter");
    const auto file = directory.path / "input.tsv";
    {
        std::ofstream out(file);
        out << "1\t2\n";
    }
    App::Internal::DocumentExecutionLaneTestAccess::withWriterExclusion(*_document, [&] {
        EXPECT_NO_THROW(
            _sheet->setAlignment(App::Range("A1:B1"), Spreadsheet::Cell::ALIGNMENT_RIGHT)
        );
        EXPECT_NO_THROW(_sheet->setStyle(App::Range("A1:B1"), std::set<std::string> {"bold"}));
        EXPECT_NO_THROW(
            _sheet->setForeground(App::Range("A1:B1"), Base::Color(1, 0, 0, 1))
        );
        EXPECT_NO_THROW(
            _sheet->setBackground(App::Range("A1:B1"), Base::Color(0, 1, 0, 1))
        );
        EXPECT_NO_THROW(_sheet->setDisplayUnit(App::Range("A1:B1"), "mm"));
        EXPECT_NO_THROW(_sheet->setComputedUnit(App::Range("A1:B1"), Base::Unit::Length));
        EXPECT_NO_THROW(_sheet->setAlias(App::CellAddress("B1"), "SecondAlias"));
        EXPECT_NO_THROW(_sheet->setSpans(App::CellAddress("B1"), 1, 1));
        EXPECT_NO_THROW(_sheet->mergeCells(App::Range("A1:B1")));
        EXPECT_NO_THROW(_sheet->splitCell(App::CellAddress("A1")));
        EXPECT_NO_THROW(_sheet->clear(App::CellAddress("B1")));
        EXPECT_NO_THROW(_sheet->setCell("C1", "9"));
        EXPECT_TRUE(_sheet->importFromFile(file.string(), '\t', '"', '\\'));
        EXPECT_NO_THROW(_sheet->clearAll());
    });
}

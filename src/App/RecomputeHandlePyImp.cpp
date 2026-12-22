// SPDX-License-Identifier: LGPL-2.1-or-later

#include "RecomputeHandle.h"
#include "DocumentPythonCommand.h"
#include "DocumentWouldBlock.h"
#include "DocumentCommandHandle.h"
#include "private/DocumentCommandReceipt.h"
#include "private/DocumentRecomputeObservation.h"

#include <cmath>
#include <limits>
#include <sstream>

#include <Base/Interpreter.h>

#include "RecomputeHandlePy.h"
#include "RecomputeHandlePy.cpp"

using namespace App;

namespace App::Internal
{
struct RetainedRecomputeFacade
{
    static std::unique_ptr<RecomputeHandle> create(Document& document)
    {
        auto handle = std::make_unique<RecomputeHandle>(document, DocumentRecomputeId{0});
        handle->_command = std::make_unique<RecomputeCommandHandle>();
        return handle;
    }
    static void bind(RecomputeHandle& handle, const DocumentCommandHandle& command,
                     DocumentCommandRecomputeId id)
    {
        *handle._command = RecomputeCommandHandle(command, id);
        handle._id = id;
    }
};
}

namespace
{
class RetainedRecomputeHandlePy final : public RecomputeHandlePy
{
public:
    RetainedRecomputeHandlePy(RecomputeHandle* handle,
                              std::shared_ptr<Internal::DocumentCommandReceipt> token)
        : RecomputeHandlePy(handle), receipt(std::move(token)) {}
    std::shared_ptr<Internal::DocumentCommandReceipt> receipt;
};

std::optional<DocumentRecomputeSnapshot> retainedSnapshot(RecomputeHandlePy* wrapper)
{
    auto* retained = dynamic_cast<RetainedRecomputeHandlePy*>(wrapper);
    if (!retained || !retained->receipt) return std::nullopt;
    std::lock_guard lock(retained->receipt->mutex);
    if (!retained->receipt->terminal) return std::nullopt;
    const auto& command = *retained->receipt->terminal;
    DocumentRecomputeSnapshot result;
    result.id = retained->receipt->recomputeId;
    if (command.recompute) {
        result = Internal::recomputeSnapshotFromObservation(*command.recompute);
    }
    if (!command.recompute || command.state == DocumentCommandState::Failed
        || command.state == DocumentCommandState::Cancelled) {
        result.state = command.state == DocumentCommandState::Cancelled
            ? DocumentRecomputeState::Cancelled : DocumentRecomputeState::PartialFailure;
        result.diagnostic = command.diagnostic;
        if (!command.recompute) result.conflicts = command.conflicts;
    }
    return result;
}

PyObject* snapshotToPython(const DocumentRecomputeSnapshot& snapshot)
{
    Py::Dict result;
    result.setItem("id", Py::Long(static_cast<unsigned long long>(snapshot.id)));
    result.setItem("state", Py::String(documentRecomputeStateName(snapshot.state)));
    result.setItem("completed", Py::Long(snapshot.completedFeatures));
    result.setItem("failed", Py::Long(snapshot.failedFeatures));
    result.setItem("total", Py::Long(snapshot.totalFeatures));
    result.setItem("progress", Py::Float(snapshot.progress));
    result.setItem("diagnostic", Py::String(snapshot.diagnostic));
    result.setItem("terminal", Py::Boolean(snapshot.terminal()));
    // Non-zero means wait() on this snapshot is not a bounded-latency call --
    // see RecomputeHandle::wait()'s doc comment. Python and MCP callers have
    // no other way to find this out before they wait.
    result.setItem("owner_thread_features", Py::Long(snapshot.ownerThreadFeatures));
    result.setItem("conflicts",
                   Py::Object(makeRevisionConflictsPy(snapshot.conflicts), true));

    Py::List features;
    for (const auto& feature : snapshot.features) {
        Py::Dict item;
        item.setItem("feature", Py::String(feature.featureId));
        item.setItem("state", Py::String(documentRecomputeFeatureStateName(feature.state)));
        item.setItem("diagnostic", Py::String(feature.diagnostic));
        item.setItem("owner_thread", Py::Boolean(feature.ownerThreadExecution));
        item.setItem("conflicts",
                     Py::Object(makeRevisionConflictsPy(feature.conflicts), true));
        features.append(item);
    }
    result.setItem("features", features);
    return Py::new_reference_to(result);
}

}  // namespace

PyObject* App::Internal::makeRetainedRecomputeHandlePy(
    Document& document, std::shared_ptr<DocumentCommandReceipt> receipt)
{
    auto twin = RetainedRecomputeFacade::create(document);
    auto* wrapper = new RetainedRecomputeHandlePy(twin.get(), std::move(receipt));
    twin.release();
    return wrapper;
}

void App::Internal::bindRetainedRecomputeHandlePy(
    PyObject* wrapper, const DocumentCommandHandle& command,
    std::shared_ptr<DocumentCommandReceipt> receipt)
{
    auto* retained = static_cast<RetainedRecomputeHandlePy*>(wrapper);
    DocumentCommandRecomputeId id;
    {
        std::lock_guard lock(receipt->mutex);
        id = receipt->recomputeId;
    }
    RetainedRecomputeFacade::bind(*retained->getRecomputeHandlePtr(), command, id);
    retained->receipt = std::move(receipt);
}

std::string RecomputeHandlePy::representation() const
{
    std::stringstream stream;
    stream << "<RecomputeHandle id=" << getRecomputeHandlePtr()->id() << ">";
    return stream.str();
}

PyObject* RecomputeHandlePy::id(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    return PyLong_FromUnsignedLongLong(getRecomputeHandlePtr()->id());
}

PyObject* RecomputeHandlePy::status(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        if (auto snapshot = retainedSnapshot(this)) return snapshotToPython(*snapshot);
        return snapshotToPython(getRecomputeHandlePtr()->status());
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::progress(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        if (auto snapshot = retainedSnapshot(this)) return PyFloat_FromDouble(snapshot->progress);
        return PyFloat_FromDouble(getRecomputeHandlePtr()->status().progress);
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::done(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        if (auto snapshot = retainedSnapshot(this)) return PyBool_FromLong(snapshot->terminal());
        return PyBool_FromLong(getRecomputeHandlePtr()->status().terminal());
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::poll(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        if (auto snapshot = retainedSnapshot(this)) return PyBool_FromLong(snapshot->terminal());
        if (DocumentWouldBlock::isGuiThread()) {
            return PyBool_FromLong(getRecomputeHandlePtr()->status().terminal());
        }
        return PyBool_FromLong(getRecomputeHandlePtr()->poll());
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::cancel(PyObject* args)
{
    const char* reason = "recompute cancelled by caller";
    if (!PyArg_ParseTuple(args, "|s", &reason)) {
        return nullptr;
    }
    PY_TRY
    {
        return PyBool_FromLong(getRecomputeHandlePtr()->cancel(reason));
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::wait(PyObject* args)
{
    double timeoutSeconds = 360.0;
    if (!PyArg_ParseTuple(args, "|d", &timeoutSeconds)) {
        return nullptr;
    }
    if (!std::isfinite(timeoutSeconds) || timeoutSeconds < 0.0
        || timeoutSeconds > 86'400.0) {
        PyErr_SetString(PyExc_ValueError, "timeout must be finite and between 0 and 86400 seconds");
        return nullptr;
    }
    const auto milliseconds = static_cast<long long>(timeoutSeconds * 1000.0);
    PY_TRY
    {
        // RecomputeHandle::wait() refuses the GUI thread only without an
        // execution lane; with one it waits without running the Qt event loop.
        DocumentRecomputeSnapshot snapshot;
        {
            Base::PyGILStateRelease gilRelease;
            if (auto retained = retainedSnapshot(this)) {
                snapshot = std::move(*retained);
            }
            else {
                snapshot = getRecomputeHandlePtr()->wait(std::chrono::milliseconds(milliseconds));
                if (auto retained = retainedSnapshot(this)) snapshot = std::move(*retained);
            }
        }
        return snapshotToPython(snapshot);
    }
    PY_CATCH;
}

PyObject* RecomputeHandlePy::getCustomAttributes(const char* /*attr*/) const
{
    return nullptr;
}

int RecomputeHandlePy::setCustomAttributes(const char* /*attr*/, PyObject* /*obj*/)
{
    return 0;
}

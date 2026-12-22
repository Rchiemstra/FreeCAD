// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentCommandHandle.h"
#include "private/DocumentCommandReceipt.h"
#include "DocumentPythonCommand.h"

#include "DocumentCommandHandlePy.h"
#include "DocumentCommandHandlePy.cpp"

#include <Base/Interpreter.h>

#include <array>
#include <sstream>

using namespace App;

namespace
{

class RetainedCommandHandlePy final : public DocumentCommandHandlePy
{
public:
    RetainedCommandHandlePy(DocumentCommandHandle* handle,
                            std::shared_ptr<Internal::DocumentCommandReceipt> receipt)
        : DocumentCommandHandlePy(handle), receipt(std::move(receipt)) {}
    std::shared_ptr<Internal::DocumentCommandReceipt> receipt;
};

struct ReceiptObservation
{
    std::optional<DocumentCommandSnapshot> terminal;
    std::shared_ptr<const DocumentSaveOutcome> save;
};

ReceiptObservation retainedObservation(DocumentCommandHandlePy* wrapper)
{
    auto* retained = dynamic_cast<RetainedCommandHandlePy*>(wrapper);
    if (!retained || !retained->receipt) {
        return {};
    }
    std::lock_guard lock(retained->receipt->mutex);
    return {retained->receipt->terminal, retained->receipt->save};
}

ReceiptObservation observedCommand(DocumentCommandHandlePy* wrapper)
{
    auto observation = retainedObservation(wrapper);
    if (observation.terminal) {
        return observation;
    }
    auto* handle = wrapper->getDocumentCommandHandlePtr();
    auto snapshot = handle->status();
    auto save = handle->saveOutcome();
    // Publication can race the legacy lookups or archive eviction.
    observation = retainedObservation(wrapper);
    if (observation.terminal) {
        return observation;
    }
    // Never combine a live snapshot with an outcome published later.
    if (!snapshot.terminal()) {
        save.reset();
    }
    return {std::move(snapshot), std::move(save)};
}

const char* documentCommandRecomputeStateName(
    const DocumentCommandRecomputeState state) noexcept
{
    switch (state) {
        case DocumentCommandRecomputeState::Running:
            return "running";
        case DocumentCommandRecomputeState::Cancelling:
            return "cancelling";
        case DocumentCommandRecomputeState::Completed:
            return "completed";
        case DocumentCommandRecomputeState::PartialFailure:
            return "partial_failure";
        case DocumentCommandRecomputeState::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

const char* documentCommandRecomputeFeatureStateName(
    const DocumentCommandRecomputeFeatureState state) noexcept
{
    switch (state) {
        case DocumentCommandRecomputeFeatureState::Waiting:
            return "waiting";
        case DocumentCommandRecomputeFeatureState::Preparing:
            return "preparing";
        case DocumentCommandRecomputeFeatureState::Committing:
            return "committing";
        case DocumentCommandRecomputeFeatureState::Committed:
            return "committed";
        case DocumentCommandRecomputeFeatureState::Stale:
            return "stale";
        case DocumentCommandRecomputeFeatureState::Failed:
            return "failed";
        case DocumentCommandRecomputeFeatureState::Blocked:
            return "blocked";
        case DocumentCommandRecomputeFeatureState::Cancelling:
            return "cancelling";
        case DocumentCommandRecomputeFeatureState::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

constexpr std::array<const char*, 6> revisionConflictKindNames {
    "ObjectExistence",
    "ObjectModel",
    "ObjectStructure",
    "DocumentStructure",
    "UnknownModelMutation",
    "ObjectProperty",
};

const char* revisionConflictKindName(const DocumentRevisionKind kind) noexcept
{
    return revisionConflictKindNames[static_cast<std::size_t>(kind)];
}

PyObject* commandSnapshotToPython(const DocumentCommandSnapshot& snapshot)
{
    Py::Dict result;
    result.setItem("id", Py::Long(static_cast<unsigned long long>(snapshot.id)));
    result.setItem("kind", Py::String(documentCommandKindName(snapshot.kind)));
    result.setItem("state", Py::String(documentCommandStateName(snapshot.state)));
    result.setItem("progress", Py::Float(snapshot.progress));
    result.setItem("diagnostic", Py::String(snapshot.diagnostic));
    result.setItem("terminal", Py::Boolean(snapshot.terminal()));
    result.setItem("conflicts",
                   Py::Object(makeRevisionConflictsPy(snapshot.conflicts), true));

    if (snapshot.recompute) {
        Py::Dict recompute;
        recompute.setItem("id", Py::Long(static_cast<unsigned long long>(snapshot.recompute->id)));
        recompute.setItem(
            "state",
            Py::String(documentCommandRecomputeStateName(snapshot.recompute->state)));
        recompute.setItem("completed", Py::Long(snapshot.recompute->completedFeatures));
        recompute.setItem("failed", Py::Long(snapshot.recompute->failedFeatures));
        recompute.setItem("total", Py::Long(snapshot.recompute->totalFeatures));
        recompute.setItem("progress", Py::Float(snapshot.recompute->progress));
        recompute.setItem("diagnostic", Py::String(snapshot.recompute->diagnostic));
        recompute.setItem("terminal", Py::Boolean(snapshot.recompute->terminal()));
        recompute.setItem(
            "conflicts",
            Py::Object(makeRevisionConflictsPy(snapshot.recompute->conflicts), true));

        Py::List features;
        for (const auto& feature : snapshot.recompute->features) {
            Py::Dict item;
            item.setItem("feature", Py::String(feature.featureId));
            item.setItem(
                "state",
                Py::String(documentCommandRecomputeFeatureStateName(feature.state)));
            item.setItem("diagnostic", Py::String(feature.diagnostic));
            item.setItem("executed", Py::Boolean(feature.executed));
            item.setItem(
                "conflicts",
                Py::Object(makeRevisionConflictsPy(feature.conflicts), true));
            features.append(item);
        }
        recompute.setItem("features", features);
        result.setItem("recompute", recompute);
    }

    return Py::new_reference_to(result);
}

void ensureDocumentCommandHandleTypeRegistered()
{
    static bool registered = false;
    if (registered) {
        return;
    }
    PyObject* module = PyImport_AddModule("FreeCAD.App");
    Base::Interpreter().addType(&DocumentCommandHandlePy::Type, module, "DocumentCommandHandle");
    registered = true;
}

}  // namespace

std::string DocumentCommandHandlePy::representation() const
{
    std::stringstream stream;
    stream << "<DocumentCommandHandle id=" << getDocumentCommandHandlePtr()->id() << ">";
    return stream.str();
}

PyObject* DocumentCommandHandlePy::id(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    return PyLong_FromUnsignedLongLong(getDocumentCommandHandlePtr()->id());
}

PyObject* DocumentCommandHandlePy::status(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        const auto observation = observedCommand(this);
        Py::Object result(commandSnapshotToPython(*observation.terminal), true);
        if (observation.save) {
            Py::Dict(result).setItem("save_result",
                                     Py::Object(makeDocumentSaveOutcomePy(*observation.save), true));
        }
        return Py::new_reference_to(result);
    }
    PY_CATCH;
}

PyObject* DocumentCommandHandlePy::progress(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        return PyFloat_FromDouble(observedCommand(this).terminal->progress);
    }
    PY_CATCH;
}

PyObject* DocumentCommandHandlePy::done(PyObject* args)
{
    if (!PyArg_ParseTuple(args, "")) {
        return nullptr;
    }
    PY_TRY
    {
        return PyBool_FromLong(observedCommand(this).terminal->terminal());
    }
    PY_CATCH;
}

PyObject* DocumentCommandHandlePy::cancel(PyObject* args)
{
    const char* reason = "command cancelled by caller";
    if (!PyArg_ParseTuple(args, "|s", &reason)) {
        return nullptr;
    }
    PY_TRY
    {
        return PyBool_FromLong(getDocumentCommandHandlePtr()->cancel(reason));
    }
    PY_CATCH;
}

PyObject* DocumentCommandHandlePy::getCustomAttributes(const char* /*attr*/) const
{
    return nullptr;
}

int DocumentCommandHandlePy::setCustomAttributes(const char* /*attr*/, PyObject* /*obj*/)
{
    return 0;
}

PyObject* App::makeDocumentCommandHandlePy(const DocumentCommandHandle& handle)
{
    ensureDocumentCommandHandleTypeRegistered();
    return new DocumentCommandHandlePy(new DocumentCommandHandle(handle));
}

PyObject* App::Internal::makeRetainedDocumentCommandHandlePy(
    const DocumentCommandHandle& handle, std::shared_ptr<DocumentCommandReceipt> receipt)
{
    ensureDocumentCommandHandleTypeRegistered();
    auto twin = std::make_unique<DocumentCommandHandle>(handle);
    auto* wrapper = new RetainedCommandHandlePy(twin.get(), std::move(receipt));
    twin.release();
    return wrapper;
}

void App::Internal::bindRetainedDocumentCommandHandlePy(
    PyObject* wrapper, const DocumentCommandHandle& handle,
    std::shared_ptr<DocumentCommandReceipt> receipt)
{
    auto* retained = static_cast<RetainedCommandHandlePy*>(wrapper);
    *retained->getDocumentCommandHandlePtr() = handle;
    retained->receipt = std::move(receipt);
}

PyObject* App::makeRevisionConflictsPy(
    const std::vector<DocumentRevisionConflict>& conflicts)
{
    Py::List result;
    for (const auto& conflict : conflicts) {
        Py::Dict item;
        item.setItem("kind", Py::String(revisionConflictKindName(conflict.key.kind)));
        item.setItem("subject", Py::String(conflict.key.subject));
        if (conflict.key.kind == DocumentRevisionKind::ObjectProperty) {
            item.setItem("property_name", Py::String(conflict.key.propertyName));
        }
        item.setItem("expected", Py::Long(conflict.expected));
        item.setItem("current", Py::Long(conflict.current));
        result.append(item);
    }
    return Py::new_reference_to(result);
}

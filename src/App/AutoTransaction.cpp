// SPDX-License-Identifier: LGPL-2.1-or-later

/****************************************************************************
 *   Copyright (c) 2019 Zheng Lei (realthunder) <realthunder.dev@gmail.com> *
 *                                                                          *
 *   This file is part of the FreeCAD CAx development system.               *
 *                                                                          *
 *   This library is free software; you can redistribute it and/or          *
 *   modify it under the terms of the GNU Library General Public            *
 *   License as published by the Free Software Foundation; either           *
 *   version 2 of the License, or (at your option) any later version.       *
 *                                                                          *
 *   This library  is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of         *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the          *
 *   GNU Library General Public License for more details.                   *
 *                                                                          *
 *   You should have received a copy of the GNU Library General Public      *
 *   License along with this library; see the file COPYING.LIB. If not,     *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,          *
 *   Suite 330, Boston, MA  02111-1307, USA                                 *
 *                                                                          *
 ****************************************************************************/


#include <Base/Interpreter.h>
#include <Base/Tools.h>

#include "AutoTransaction.h"
#include "Application.h"
#include "Document.h"
#include "DocumentExecutionLane.h"
#include "DocumentLifetimeSnapshot.h"
#include "DocumentWouldBlock.h"
#include "Transactions.h"


FC_LOG_LEVEL_INIT("App", true, true)

using namespace App;

namespace
{
enum class TransactionOwnerAccess
{
    Direct,
    Dispatch,
};

std::optional<TransactionOwnerAccess> transactionOwnerAccess(Document& document)
{
    if (!MainThreadSignalConfig::hasHooks() || document.isCollaborationOwnerThread()) {
        return TransactionOwnerAccess::Direct;
    }
    if (!document.executionLane() || !DocumentWouldBlock::isGuiThread()) {
        return std::nullopt;
    }
    return TransactionOwnerAccess::Dispatch;
}

void requireGlobalTransactionOwner()
{
    if (MainThreadSignalConfig::hasHooks() && !MainThreadSignalConfig::isMainThread()) {
        throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
    }
}

auto admitDocuments(Application& application)
{
    std::vector<std::unique_ptr<Internal::DocumentLifetimeAdmission>> admissions;
    for (const auto& handle : Internal::DocumentLifetimeHandle::snapshot(application)) {
        if (auto admission = handle.admit()) {
            admissions.push_back(std::move(admission));
        }
    }
    return admissions;
}
void logTransactionDescription(const char* action, const std::string& name, const char* suffix = "")
{
    FC_LOG(action << " '" << name << "'" << suffix);
}
}  // namespace

AutoTransaction::AutoTransaction(int tid)
    : tid(tid)
{

}
AutoTransaction::AutoTransaction(Document* doc, const std::string& name)
    : AutoTransaction(doc->openTransaction(name))
{
    
}

AutoTransaction::~AutoTransaction()
{
    try {
        close(TransactionCloseMode::Commit);
    }
    catch (const Base::Exception& e) {
        FC_WARN("could not close transaction: " << e.what());
    }
}

void AutoTransaction::close(TransactionCloseMode mode)
{
    if (tid != NullTransaction) {
        GetApplication().closeActiveTransaction(mode, tid);
        tid = 0;
    }
}

int Application::setActiveTransaction(TransactionName name)
{
    if (name.name.empty()) {
        name.name = "Command";
    }

    if (_pActiveDoc != nullptr) {
        const auto access = transactionOwnerAccess(*_pActiveDoc);
        if (!access) {
            throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
        }
        if (*access == TransactionOwnerAccess::Dispatch) {
            Document* document = _pActiveDoc;
            return document->executionLane()->dispatchToOwner(
                [document, name = std::move(name)]() mutable {
                    return document->setActiveTransaction(std::move(name));
                });
        }
        return _pActiveDoc->setActiveTransaction(name);
    }
    requireGlobalTransactionOwner();
    return openGlobalTransaction(name);
}

int Application::openGlobalTransaction(TransactionName name)
{
    if (name.name.empty()) {
        name.name = "Command";
    }

    FC_WARN("Setting a global transaction with name='" << name.name);
    while (true) { int globalId = NullTransaction;
        bool temporary = false;
        {
            std::lock_guard<std::mutex> lock(_transactionStateMutex);
            globalId = _globalTransactionID;
            if (globalId != NullTransaction) {
                temporary = _activeTransactionDescriptions.at(globalId).name.temporary;
            }
        }
        if (globalId != NullTransaction && temporary) {
            setTransactionName(globalId, name);
            std::lock_guard<std::mutex> lock(_transactionStateMutex);
            if (_globalTransactionID == globalId) {
                return globalId;
            }
            continue;
        }

        FC_LOG("set global transaction '" << name.name << "'");
        if (globalId != NullTransaction) {
            if (!commitTransaction(globalId)) {
                FC_WARN("could not close current global transaction");
                std::lock_guard<std::mutex> lock(_transactionStateMutex);
                if (_globalTransactionID == globalId) {
                    return globalId;
                }
                continue;
            }
        }

        const int newId = Transaction::getNewID();
        {
            std::lock_guard<std::mutex> lock(_transactionStateMutex);
            if (_globalTransactionID != NullTransaction) {
                continue;
            }
            _globalTransactionID = newId;
            _activeTransactionDescriptions.emplace(
                newId,
                TransactionDescription {
                    .initiator = nullptr,
                    .name = name
                }
            );
        }
        logTransactionDescription("transaction rename to", name.name);
        return newId;
    }
}
int Application::getGlobalTransaction() const
{
    std::lock_guard<std::mutex> lock(_transactionStateMutex);
    return _globalTransactionID;
}
bool Application::transactionIsActive(int tid) const
{
    return transactionDescription(tid) != std::nullopt;
}
std::string Application::getTransactionName(int tid) const
{
    auto desc = transactionDescription(tid);
    return desc ? desc->name.name : "";
}
bool Application::transactionTmpName(int tid) const
{
    auto desc = transactionDescription(tid);
    return desc ? desc->name.temporary : false;
}
Document* Application::transactionInitiator(int tid) const
{
    auto desc = transactionDescription(tid);
    return desc ? desc->initiator : nullptr;
}
std::optional<TransactionDescription> Application::transactionDescription(int tid) const
{
    if (tid == NullTransaction) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(_transactionStateMutex);
    auto found = _activeTransactionDescriptions.find(tid);
    if (found != _activeTransactionDescriptions.end()) {
        return std::optional<TransactionDescription>(found->second);
    }
    return std::nullopt;
}
void Application::setTransactionDescription(int tid, const TransactionDescription& desc)
{
    if (tid == NullTransaction) {
        return;
    }
    std::optional<TransactionDescription> previous;
    {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        auto found = _activeTransactionDescriptions.find(tid);
        if (found == _activeTransactionDescriptions.end()) {
            _activeTransactionDescriptions.emplace(tid, desc);
        }
        else if (found->second.name.temporary) {
            previous = found->second;
        }
        else {
            return;
        }
    }
    if (previous) {
        // Callbacks must run outside the map lock. Only replace the same
        // description afterwards; a close or newer rename must not be undone.
        for (const auto& admission : admitDocuments(*this)) {
            admission->document()->renameTransaction(desc.name.name, tid);
        }
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        auto found = _activeTransactionDescriptions.find(tid);
        if (found == _activeTransactionDescriptions.end()
            || found->second.initiator != previous->initiator
            || found->second.name.name != previous->name.name
            || found->second.name.temporary != previous->name.temporary) {
            return;
        }
        found->second = desc;
    }
    logTransactionDescription("transaction rename to", desc.name.name);
}
void Application::setTransactionName(int tid, const TransactionName& name)
{
    if (tid == NullTransaction) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        auto found = _activeTransactionDescriptions.find(tid);
        if (found == _activeTransactionDescriptions.end() || !found->second.name.temporary) {
            return;
        }
        found->second.name = name;
    }
    logTransactionDescription("transaction rename to", name.name);
    for (const auto& admission : admitDocuments(*this)) {
        admission->document()->renameTransaction(name.name, tid);
    }
}

bool Application::closeActiveTransaction(TransactionCloseMode mode, int id)
{
    bool abort = (mode == TransactionCloseMode::Abort);

    if (id == NullTransaction && _pActiveDoc != nullptr) {
        id = _pActiveDoc->getBookedTransactionID();
    }
    {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        if (id == NullTransaction) {
            id = _globalTransactionID;
        }
        if (id == NullTransaction || !_closingTransactions.insert(id).second) {
            return false;
        }
    }
    Base::ScopeGuard closingGuard([&] {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        _closingTransactions.erase(id);
    });

    // Capture identities without retaining admissions across callbacks. Observers
    // may close another participant before its turn.
    struct Participant
    {
        Internal::DocumentLifetimeHandle handle;
        DocumentIdentity identity;
        bool dispatch {false};
    };
    bool ownsDocument = false;
    std::vector<Participant> participants;
    for (const auto& handle : Internal::DocumentLifetimeHandle::snapshot(*this)) {
        auto admission = handle.admit();
        if (!admission) {
            continue;
        }
        auto* document = admission->document();
        ownsDocument = ownsDocument || document->isCollaborationOwnerThread();
        if (document->getBookedTransactionID() != id) {
            continue;
        }
        if (document->isTransactionLocked() || document->transacting()) {
            FC_LOG("pending " << (abort ? "abort" : "close") << " transaction");
            return false;
        }
        if (document->transacting()) {
            FC_LOG("pending " << (abort ? "abort" : "close") << " transaction");
            return false;
        }
        participants.push_back({handle, admission->identity(), false});
    }

    // A shared transaction ID does not provide atomic rollback or publication
    // across documents.  Reject the commit before closing any participant;
    // callers can still abort the pending group without leaving partial history.
    if (!abort && participants.size() > 1) {
        FC_WARN("cannot commit transaction " << id
                                               << " across multiple documents without a typed "
                                                  "atomic adapter");
        return false;
    }

    if (MainThreadSignalConfig::hasHooks()) {
        if (participants.empty()) {
            if (!MainThreadSignalConfig::isMainThread() && !ownsDocument) {
                throw DocumentWouldBlock(
                    "transaction control from a foreign thread is unavailable in the GUI");
            }
        }
        else {
            for (auto& participant : participants) {
                auto admission = participant.handle.admit(participant.identity);
                if (!admission) {
                    continue;
                }
                const auto access = transactionOwnerAccess(*admission->document());
                if (!access) {
                    throw DocumentWouldBlock(
                        "transaction control from a foreign thread is unavailable in the GUI");
                }
                participant.dispatch = (*access == TransactionOwnerAccess::Dispatch);
            }
        }
    }

    std::string transactionName;
    std::optional<TransactionDescription> transactionDescription;
    bool clearedGlobalTransaction = false;
    {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        const auto found = _activeTransactionDescriptions.find(id);
        if (found != _activeTransactionDescriptions.end()) {
            transactionDescription = found->second;
            transactionName = transactionDescription->name.name;
            _activeTransactionDescriptions.erase(found);
        }
        if (id == _globalTransactionID) {
            _globalTransactionID = NullTransaction;
            clearedGlobalTransaction = true;
        }
    }
    logTransactionDescription("close transaction", transactionName, abort ? " 1" : " 0");

    try {
        TransactionSignaller signaller(abort, false);

        for (const auto& participant : participants) {
            auto admission = participant.handle.admit(participant.identity);
            if (!admission || admission->document()->getBookedTransactionID() != id) {
                continue;
            }
            auto* doc = admission->document();
            const auto closeDocument = [doc, abort]() {
                if (abort) {
                    doc->abortApplicationTransactionThroughCoordinator();
                }
                else {
                    static_cast<void>(doc->commitApplicationTransactionThroughCoordinator());
                }
            };
            if (participant.dispatch) {
                doc->executionLane()->dispatchToOwner(closeDocument);
            }
            else {
                closeDocument();
            }
        }
    }
    catch (...) {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        if (transactionDescription) {
            _activeTransactionDescriptions.emplace(id, *transactionDescription);
        }
        if (clearedGlobalTransaction && _globalTransactionID == NullTransaction) {
            _globalTransactionID = id;
        }
        throw;
    }

    return true;
}
bool Application::commitTransaction(int tid)
{
    return  closeActiveTransaction(TransactionCloseMode::Commit, tid);
}
bool Application::abortTransaction(int tid)
{
    return closeActiveTransaction(TransactionCloseMode::Abort, tid);
}

////////////////////////////////////////////////////////////////////////

TransactionLocker::TransactionLocker(Document* doc, bool lock)
    : active(lock)
    , doc(doc)
{
    if (lock) {
        doc->lockTransaction();
    }
}

TransactionLocker::~TransactionLocker()
{
    if (active) {
        try {
            activate(false);
            return;
        }
        catch (Base::Exception& e) {
            e.reportException();
        }
        catch (Py::Exception&) {
            Base::PyException e;
            e.reportException();
        }
        catch (std::exception& e) {
            FC_ERR(e.what());
        }
        catch (...) {
        }
        FC_ERR("Exception when unlocking transaction");
    }
}

void TransactionLocker::activate(bool enable)
{
    if (active == enable) {
        return;
    }

    active = enable;
    if (active) {
        doc->lockTransaction();
        return;
    }

    doc->unlockTransaction();
}

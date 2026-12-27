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

    auto activeHandle = Internal::DocumentLifetimeHandle::active(*this);
    if (!activeHandle) {
        requireGlobalTransactionOwner();
        return openGlobalTransaction(name);
    }
    auto admission = activeHandle->admit();
    if (!admission) {
        return NullTransaction;
    }
    auto* document = admission->document();
    const auto access = transactionOwnerAccess(*document);
    if (!access) {
        throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
    }
    if (*access == TransactionOwnerAccess::Direct) {
        return document->setActiveTransaction(name);
    }
    const auto identity = admission->identity();
    auto lane = document->executionLane()->shared_from_this();
    // Release before waiting; owner dispatch re-admits the exact identity so a
    // closed or replaced selection fails closed instead of booking globally.
    admission.reset();
    return lane->dispatchToOwner(
        [handle = *activeHandle, identity, name = std::move(name)]() mutable {
            auto ownerAdmission = handle.admit(identity);
            if (!ownerAdmission) {
                return NullTransaction;
            }
            return ownerAdmission->document()->setActiveTransaction(std::move(name));
        });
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
        for (const auto& handle : Internal::DocumentLifetimeHandle::snapshot(*this)) {
            auto admission = handle.admit();
            if (!admission) {
                continue;
            }
            auto* document = admission->document();
            if (document->getBookedTransactionID() != tid) {
                continue;
            }
            document->renameTransaction(desc.name.name, tid);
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
    for (const auto& handle : Internal::DocumentLifetimeHandle::snapshot(*this)) {
        auto admission = handle.admit();
        if (!admission) {
            continue;
        }
        auto* document = admission->document();
        if (document->getBookedTransactionID() != tid) {
            continue;
        }
        document->renameTransaction(name.name, tid);
    }
}

bool Application::closeActiveTransaction(TransactionCloseMode mode, int id)
{
    bool abort = (mode == TransactionCloseMode::Abort);

    if (id == NullTransaction) {
        if (auto activeHandle = Internal::DocumentLifetimeHandle::active(*this)) {
            auto admission = activeHandle->admit();
            if (!admission) {
                return false;
            }
            id = admission->document()->getBookedTransactionID();
        }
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
    // Shared with a queued close, so the clean-up runs when that close has run or was dropped.
    struct CloseCleanup
    {
        CloseCleanup(Application* app, int transactionId)
            : application(app)
            , id(transactionId)
        {}
        CloseCleanup(const CloseCleanup&) = delete;
        CloseCleanup(CloseCleanup&&) = delete;
        CloseCleanup& operator=(const CloseCleanup&) = delete;
        CloseCleanup& operator=(CloseCleanup&&) = delete;
        ~CloseCleanup()
        {
            std::lock_guard<std::mutex> lock(application->_transactionStateMutex);
            if (eraseDescription) {
                application->_activeTransactionDescriptions.erase(id);
            }
            if (eraseClosingMark) {
                application->_closingTransactions.erase(id);
            }
        }

        Application* application;
        int id;
        bool eraseDescription {false};
        bool eraseClosingMark {true};
    };
    const auto cleanup = std::make_shared<CloseCleanup>(this, id);

    // Capture identities without retaining admissions across callbacks. Observers
    // may close another participant before its turn.
    struct Participant
    {
        Internal::DocumentLifetimeHandle handle;
        DocumentIdentity identity;
        bool dispatch {false};
    };
    bool ownsDocument = false;
    bool foreignThread = false;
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
        bool dispatch = false;
        if (MainThreadSignalConfig::hasHooks()) {
            const auto access = transactionOwnerAccess(*document);
            if (!access) {
                foreignThread = true;
            }
            else {
                dispatch = (*access == TransactionOwnerAccess::Dispatch);
            }
        }
        participants.push_back({handle, admission->identity(), dispatch});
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
        if (foreignThread
            || (participants.empty() && !MainThreadSignalConfig::isMainThread()
                && !ownsDocument)) {
            throw DocumentWouldBlock(
                "transaction control from a foreign thread is unavailable in the GUI");
        }
    }

    std::string transactionName;
    bool clearedGlobalTransaction = false;
    {
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        const auto found = _activeTransactionDescriptions.find(id);
        if (found != _activeTransactionDescriptions.end()) {
            transactionName = found->second.name.name;
        }
        if (id == _globalTransactionID) {
            _globalTransactionID = NullTransaction;
            clearedGlobalTransaction = true;
        }
        cleanup->eraseDescription = true;
    }
    logTransactionDescription("close transaction", transactionName, abort ? " 1" : " 0");

    bool closed = false;
    Base::ScopeGuard restoreTransaction([&] {
        if (closed) {
            return;
        }
        std::lock_guard<std::mutex> lock(_transactionStateMutex);
        // A queued close may still run; it must not erase the restored state.
        cleanup->eraseDescription = false;
        cleanup->eraseClosingMark = false;
        _closingTransactions.erase(id);
        if (clearedGlobalTransaction && _globalTransactionID == NullTransaction) {
            _globalTransactionID = id;
        }
    });

    TransactionSignaller signaller(abort, false);

    for (const auto& participant : participants) {
        auto admission = participant.handle.admit(participant.identity);
        if (!admission || admission->document()->getBookedTransactionID() != id) {
            continue;
        }
        auto* doc = admission->document();
        // Shared: the lane may still hold a copy of closeDocument after the caller timed out.
        const auto started = std::make_shared<std::atomic_bool>(false);
        const auto closeDocument = [doc, abort, started]() {
            started->store(true, std::memory_order_release);
            if (abort) {
                doc->abortApplicationTransactionThroughCoordinator();
            }
            else {
                static_cast<void>(doc->commitApplicationTransactionThroughCoordinator());
            }
        };
        if (!participant.dispatch) {
            closeDocument();
            continue;
        }
        try {
            doc->executionLane()->dispatchToOwner(closeDocument);
        }
        catch (const DocumentWouldBlock&) {
            if (started->load(std::memory_order_acquire)) {
                throw;
            }
            // The lane is busy; queue the close to run once the recompute is idle.
            const auto queuedClose =
                [handle = participant.handle, identity = participant.identity, id, abort, cleanup]() {
                    try {
                        const auto admission = handle.admit(identity);
                        if (!admission) {
                            return;
                        }
                        auto* queuedDocument = admission->document();
                        if (queuedDocument->getBookedTransactionID() != id) {
                            return;
                        }
                        TransactionSignaller signaller(abort, false);
                        if (abort) {
                            queuedDocument->abortApplicationTransactionThroughCoordinator();
                        }
                        else {
                            static_cast<void>(
                                queuedDocument->commitApplicationTransactionThroughCoordinator()
                            );
                        }
                    }
                    catch (const Base::Exception& e) {
                        e.reportException();
                    }
                    catch (const std::exception& e) {
                        Base::Console().error("Deferred transaction close failed: {}\n", e.what());
                    }
                };
            static_cast<void>(doc->executionLane()->postToOwnerWhenIdle(queuedClose));
        }
    }
    closed = true;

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

// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2002 Jürgen Riegel <juergen.riegel@web.de>              *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This library is free software; you can redistribute it and/or         *
 *   modify it under the terms of the GNU Library General Public           *
 *   License as published by the Free Software Foundation; either          *
 *   version 2 of the License, or (at your option) any later version.      *
 *                                                                         *
 *   This library  is distributed in the hope that it will be useful,      *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this library; see the file COPYING.LIB. If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,         *
 *   Suite 330, Boston, MA  02111-1307, USA                                *
 *                                                                         *
 ***************************************************************************/

#include <bitset>
#include <stack>
#include <deque>
#include <iostream>
#include <sstream>
#include <utility>
#include <set>
#include <memory>
#include <new>
#include <string>
#include <map>
#include <vector>
#include <list>
#include <algorithm>
#include <iterator>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <ranges>
#include <thread>

#include <boost/algorithm/string.hpp>
#include <boost/bimap.hpp>
#include <boost/graph/strong_components.hpp>
#include <boost/graph/topological_sort.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <boost/scope_exit.hpp>

#include <boost/regex.hpp>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QEventLoop>
#include <QString>

#include <FCConfig.h>

#include <App/DocumentPy.h>
#include <Base/Interpreter.h>
#include <Base/Console.h>
#include <Base/Exception.h>
#include <Base/FileInfo.h>
#include <Base/TimeInfo.h>
#include <Base/Reader.h>
#include <Base/Writer.h>
#include <Base/Persistence.h>
#include <Base/Profiler.h>
#include <Base/Tools.h>
#include <Base/XMLTools.h>
#include <Base/Uuid.h>
#include <Base/Sequencer.h>
#include <Base/Stream.h>
#include <Base/UnitsApi.h>

#include "Document.h"
#include "ScopedDocumentMutation.h"
#include "ExternalSourceDependency.h"
#include "private/PreparedLabelReferenceUpdates.h"
#include "DocumentPresentationBoundary.h"
#include "DocumentExecutionLane.h"
#include "DocumentHandle.h"
#include "DocumentRecomputeCoordinator.h"
#include "DocumentWouldBlock.h"
#include "private/CollaborationStructuralMutationRecorder.h"
#include "private/DocumentP.h"
#include "private/LinkSearchReads.h"
#include "private/RecomputeBacklinkTarget.h"
#include "private/PropertyLinkSetterScope.h"
#include "Application.h"
#include "AutoTransaction.h"
#include "BackupPolicy.h"
#include "CollaborationRegistry.h"
#include "DocumentFileWriter.h"
#include "DocumentCollaborationService.h"
#include "DocumentRevisionIndex.h"
#include "ExpressionParser.h"
#include "GenericIsolatedRecompute.h"
#include "GeoFeature.h"
#include "License.h"
#include "Link.h"
#include "MergeDocuments.h"
#include "MutationClassification.h"
#include "PropertyPythonObject.h"
#include "RecomputeHandle.h"
#include "StringHasher.h"
#include "Transactions.h"

#ifdef _MSC_VER
#include <zipios++/zipios-config.h>
#endif
#include <zipios++/zipfile.h>
#include <zipios++/zipinputstream.h>
#include <zipios++/zipoutputstream.h>
#include <zipios++/meta-iostreams.h>


FC_LOG_LEVEL_INIT("App", true, true, true)

using Base::Console;
using Base::streq;
using Base::Writer;
using namespace App;
using namespace boost;
using namespace zipios;

#if FC_DEBUG
#define FC_LOGFEATUREUPDATE
#endif

namespace fs = std::filesystem;

namespace
{

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
std::atomic<App::Internal::DocumentPostDurableSaveCheckpointHook>
    postDurableSaveCheckpointHook {nullptr};

void invokePostDurableSaveCheckpoint(
    const App::Internal::DocumentPostDurableSaveCheckpoint checkpoint)
{
    if (const auto hook = postDurableSaveCheckpointHook.load(std::memory_order_acquire)) {
        hook(checkpoint);
    }
}

std::atomic<App::Internal::DocumentRecomputeTeardownListCaptureHook>
    recomputeTeardownListCaptureHook {nullptr};

void invokeRecomputeTeardownListCapture(const App::Document& document)
{
    if (const auto hook = recomputeTeardownListCaptureHook.load(std::memory_order_acquire)) {
        hook(document);
    }
}
#endif

bool transactionStateBlocksRecoveryWrite(const DocumentP& documentPrivate)
{
    return documentPrivate.bookedTransaction != NullTransaction
        || documentPrivate.activeUndoTransaction != nullptr || documentPrivate.committing;
}

enum class FilePathIdentity
{
    Distinct,
    Same,
    Indeterminate,
};

fs::path filePathFromUtf8(const std::string_view path)
{
#ifdef FC_OS_WIN32
    return fs::path(QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size()))
                        .toStdWString());
#else
    return fs::path(path);
#endif
}

bool platformPathsEqual(const fs::path& left, const fs::path& right)
{
#ifdef FC_OS_WIN32
    return QString::compare(QString::fromStdWString(left.native()),
                            QString::fromStdWString(right.native()),
                            Qt::CaseInsensitive)
        == 0;
#else
    return left == right;
#endif
}

FilePathIdentity compareFilePathIdentityNoThrow(const std::string_view leftText,
                                                const std::string_view rightText) noexcept
{
    if (leftText.empty() || rightText.empty()) {
        return FilePathIdentity::Distinct;
    }
    if (leftText == rightText) {
        return FilePathIdentity::Same;
    }

    try {
        std::error_code leftError;
        std::error_code rightError;
        auto left = fs::absolute(filePathFromUtf8(leftText), leftError);
        auto right = fs::absolute(filePathFromUtf8(rightText), rightError);
        if (leftError || rightError) {
            return FilePathIdentity::Indeterminate;
        }
        left = left.lexically_normal();
        right = right.lexically_normal();
        if (platformPathsEqual(left, right)) {
            return FilePathIdentity::Same;
        }

        std::error_code equivalentError;
        if (fs::equivalent(left, right, equivalentError)) {
            // Covers hard links and existing symbolic-link aliases.
            return FilePathIdentity::Same;
        }

        leftError.clear();
        rightError.clear();
        auto canonicalLeft = fs::weakly_canonical(left, leftError);
        auto canonicalRight = fs::weakly_canonical(right, rightError);
        if (leftError || rightError) {
            // Fail closed if filesystem identity cannot be established.  A
            // copy must never risk replacing the canonical document.
            return FilePathIdentity::Indeterminate;
        }
        return platformPathsEqual(canonicalLeft.lexically_normal(),
                                  canonicalRight.lexically_normal())
            ? FilePathIdentity::Same
            : FilePathIdentity::Distinct;
    }
    catch (...) {
        return FilePathIdentity::Indeterminate;
    }
}

bool sameFileChanges(const DocumentFileChanges left, const DocumentFileChanges right)
{
    return left.toUnderlyingType() == right.toUnderlyingType();
}

std::string sha256FileForSaveGuard(const std::string& path)
{
    QFile file(QString::fromUtf8(path.c_str()));
    static_cast<void>(file.open(QIODevice::ReadOnly));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    static_cast<void>(hash.addData(&file));
    return hash.result().toHex().toStdString();
}

void rememberCanonicalFileMetadata(DocumentP& document)
{
    const QFileInfo info(QString::fromUtf8(document.canonicalSavePath.c_str()));
    document.canonicalFileSize = info.size();
    document.canonicalFileModifiedMs = info.lastModified().toMSecsSinceEpoch();
}

class ScopedExternalChangeSave
{
public:
    explicit ScopedExternalChangeSave(DocumentP& document) : document(document)
    {
        const std::lock_guard lock(document.canonicalFileMetadataMutex);
        ++document.fileSavesInProgress;
    }
    ~ScopedExternalChangeSave()
    {
        const std::lock_guard lock(document.canonicalFileMetadataMutex);
        --document.fileSavesInProgress;
    }
    ScopedExternalChangeSave(const ScopedExternalChangeSave&) = delete;
    ScopedExternalChangeSave& operator=(const ScopedExternalChangeSave&) = delete;

private:
    DocumentP& document;
};

bool isSerializedPropertyStatusDelta(const Property& property, const unsigned long oldStatus)
{
    const auto changed = oldStatus ^ property.getStatus();
    constexpr unsigned long serializedStatusMask =
        (1UL << Property::ReadOnly) | (1UL << Property::Hidden)
        | (1UL << Property::Transient) | (1UL << Property::Output)
        | (1UL << Property::LockDynamic) | (1UL << Property::Ordered)
        | (1UL << Property::EvalOnRestore) | (1UL << Property::CopyOnChange)
        | (1UL << Property::UserEdit);
    return (changed & serializedStatusMask) != 0;
}

bool propertyStatusChangeAffectsPersistence(const Property& property,
                                            const unsigned long oldStatus)
{
    if (!isSerializedPropertyStatusDelta(property, oldStatus)
        || property.testStatus(Property::PropNoPersist)) {
        return false;
    }
    // The archive serializes these status bits independently of whether a
    // property's value is transient.  A static Prop_Transient property can,
    // for example, still persist a Hidden or ReadOnly status transition.
    return true;
}

DocumentP::TransactionalFileChangeTokenState transactionalTokens(
    const DocumentP::FileChangeTokenState& tokens)
{
    return {tokens.model.transactional, tokens.appearance.transactional,
            tokens.compatibility.transactional};
}

std::array<std::uint64_t, 6> allFileChangeTokens(const DocumentP::FileChangeTokenState& tokens)
{
    return {tokens.model.transactional, tokens.model.sticky,
            tokens.appearance.transactional, tokens.appearance.sticky,
            tokens.compatibility.transactional, tokens.compatibility.sticky};
}

DocumentP::FileChangeTokenState fileChangeTokensFromArray(
    const std::array<std::uint64_t, 6>& tokens)
{
    return {{tokens[0], tokens[1]}, {tokens[2], tokens[3]}, {tokens[4], tokens[5]}};
}

void emitSaveOutcomeSafely(Document& document, const DocumentSaveOutcome& outcome) noexcept
{
    // Persistence is already decided when this notification is emitted. A UI,
    // script, or addon observer must not turn Written/Unchanged into an
    // exception or prevent a structured failure from reaching its caller.
    try {
        document.signalSaveOutcome()(document, outcome);
    }
    catch (const Base::Exception& exception) {
        FC_ERR("Save-outcome observer failed: " << exception.what());
    }
    catch (const std::exception& exception) {
        FC_ERR("Save-outcome observer failed: " << exception.what());
    }
    catch (...) {
        FC_ERR("Save-outcome observer failed with an unknown exception");
    }
}

void emitFileChangeStateSafely(Document& document) noexcept
{
    try {
        document.signalFileChangeStateChanged()(document);
    }
    catch (const Base::Exception& exception) {
        FC_ERR("File-change-state observer failed: " << exception.what());
    }
    catch (const std::exception& exception) {
        FC_ERR("File-change-state observer failed: " << exception.what());
    }
    catch (...) {
        FC_ERR("File-change-state observer failed with an unknown exception");
    }
}

void appendPostDurableSaveWarningNoThrow(std::vector<std::string>& warnings,
                                         const char* phase,
                                         const char* detail) noexcept
{
    try {
        std::string warning("Post-save ");
        warning += phase;
        warning += " failed after durable replacement";
        if (detail && *detail) {
            warning += ": ";
            warning += detail;
        }
        warnings.push_back(std::move(warning));
    }
    catch (...) {
        // A diagnostic allocation failure cannot revoke the durable write.
    }

    try {
        FC_ERR("Post-save " << phase << " failed after durable replacement: "
                            << (detail ? detail : "unknown exception"));
    }
    catch (...) {
        // Logging is best-effort after the persistence boundary.
    }
}

template<class Callable>
void runPostDurableSaveMaintenance(std::vector<std::string>& warnings,
                                   const char* phase,
                                   Callable&& callable) noexcept
{
    try {
        std::forward<Callable>(callable)();
    }
    catch (const Base::Exception& exception) {
        appendPostDurableSaveWarningNoThrow(warnings, phase, exception.what());
    }
    catch (const std::exception& exception) {
        appendPostDurableSaveWarningNoThrow(warnings, phase, exception.what());
    }
    catch (...) {
        appendPostDurableSaveWarningNoThrow(warnings, phase, "unknown exception");
    }
}

class ScopedSaveBookkeepingProperties
{
public:
    ScopedSaveBookkeepingProperties(
        bool& saveStageActive,
        std::unordered_set<const Property*>& notificationSuppression,
        std::unordered_set<const Property*>& revisionSuppression,
        const std::initializer_list<const Property*> properties)
        : active(saveStageActive, false)
        , notifications(notificationSuppression)
        , revisions(revisionSuppression)
    {
        entries.reserve(properties.size());
        try {
            for (const auto* property : properties) {
                const bool notificationInserted = notifications.insert(property).second;
                bool revisionInserted = false;
                try {
                    revisionInserted = revisions.insert(property).second;
                }
                catch (...) {
                    if (notificationInserted) {
                        notifications.erase(property);
                    }
                    throw;
                }
                entries.push_back({property, notificationInserted, revisionInserted});
            }
        }
        catch (...) {
            release();
            throw;
        }
    }

    ScopedSaveBookkeepingProperties(const ScopedSaveBookkeepingProperties&) = delete;
    ScopedSaveBookkeepingProperties& operator=(const ScopedSaveBookkeepingProperties&) = delete;

    ~ScopedSaveBookkeepingProperties()
    {
        release();
    }

private:
    struct Entry
    {
        const Property* property;
        bool notificationInserted;
        bool revisionInserted;
    };

    void release() noexcept
    {
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->revisionInserted) {
                revisions.erase(it->property);
            }
            if (it->notificationInserted) {
                notifications.erase(it->property);
            }
        }
        entries.clear();
    }

    Base::FlagToggler<> active;
    std::unordered_set<const Property*>& notifications;
    std::unordered_set<const Property*>& revisions;
    std::vector<Entry> entries;
};

bool saveBookkeepingPropertySuppressed(const DocumentP& documentPrivate,
                                       const Property* property)
{
    return documentPrivate.suppressSaveBookkeepingNotifications && property
        && documentPrivate.saveBookkeepingPropertySuppression.contains(property);
}

void publishSaveBookkeepingPropertySignalSafely(Property& property,
                                                const char* name) noexcept
{
    try {
        property.signalChanged(property);
    }
    catch (const Base::Exception& exception) {
        FC_ERR("Save " << name << " property observer failed: " << exception.what());
    }
    catch (const std::exception& exception) {
        FC_ERR("Save " << name << " property observer failed: " << exception.what());
    }
    catch (...) {
        FC_ERR("Save " << name << " property observer failed with an unknown exception");
    }
}

void publishDocumentRelabel(Document& document)
{
    // SaveAs adopts its identity on the owner lane. Application's relabel
    // signal is a plain signal, whose GUI observers must run on the main
    // thread just like Document::signalChanged observers do. Blocking delivery
    // keeps the document alive and avoids queued tree indexes outliving it.
    std::optional<Base::PyGILStateRelease> release;
    if (!MainThreadSignalConfig::isMainThread() && Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    MainThreadSignalConfig::invoke(
        [&document] { GetApplication().signalRelabelDocument(document); }, true);
}

void publishSaveBookkeepingPropertySafely(Document& document,
                                          Property& property,
                                          const char* name,
                                          const bool relabelDocument = false,
                                          const bool publishPropertySignal = true) noexcept
{
    try {
        document.signalChanged(document, property);
    }
    catch (const Base::Exception& exception) {
        FC_ERR("Save " << name << " document observer failed: " << exception.what());
    }
    catch (const std::exception& exception) {
        FC_ERR("Save " << name << " document observer failed: " << exception.what());
    }
    catch (...) {
        FC_ERR("Save " << name << " document observer failed with an unknown exception");
    }

    if (relabelDocument) {
        try {
            publishDocumentRelabel(document);
        }
        catch (const Base::Exception& exception) {
            FC_ERR("Save global relabel observer failed: " << exception.what());
        }
        catch (const std::exception& exception) {
            FC_ERR("Save global relabel observer failed: " << exception.what());
        }
        catch (...) {
            FC_ERR("Save global relabel observer failed with an unknown exception");
        }
    }

    if (publishPropertySignal) {
        publishSaveBookkeepingPropertySignalSafely(property, name);
    }
}

void publishSaveAsIdentityAdoptionSafely(Document& document,
                                         const bool labelChanged,
                                         const bool uidChanged,
                                         const bool transientDirectoryChanged,
                                         const bool tipNameChanged,
                                         const bool modifiedDateChanged,
                                         const bool modifiedByChanged) noexcept
{
    publishSaveBookkeepingPropertySafely(document, document.FileName, "FileName");
    if (labelChanged) {
        publishSaveBookkeepingPropertySafely(document, document.Label, "Label", true);
    }

    // Uid.touch() runs the container's onChanged path but does not emit the
    // property's signalChanged channel when the UUID bytes stay unchanged.
    publishSaveBookkeepingPropertySafely(document, document.Uid, "Uid", false, false);
    if (transientDirectoryChanged) {
        publishSaveBookkeepingPropertySafely(
            document, document.TransientDir, "TransientDir");
    }
    if (uidChanged) {
        publishSaveBookkeepingPropertySignalSafely(document.Uid, "Uid");
    }
    if (tipNameChanged) {
        publishSaveBookkeepingPropertySafely(document, document.TipName, "TipName");
    }
    if (modifiedDateChanged) {
        publishSaveBookkeepingPropertySafely(
            document, document.LastModifiedDate, "LastModifiedDate");
    }
    if (modifiedByChanged) {
        publishSaveBookkeepingPropertySafely(
            document, document.LastModifiedBy, "LastModifiedBy");
    }
}

void publishCanonicalSaveMetadataSafely(Document& document,
                                        const bool tipNameChanged,
                                        const bool modifiedDateChanged,
                                        const bool modifiedByChanged) noexcept
{
    if (tipNameChanged) {
        publishSaveBookkeepingPropertySafely(document, document.TipName, "TipName");
    }
    if (modifiedDateChanged) {
        publishSaveBookkeepingPropertySafely(
            document, document.LastModifiedDate, "LastModifiedDate");
    }
    if (modifiedByChanged) {
        publishSaveBookkeepingPropertySafely(
            document, document.LastModifiedBy, "LastModifiedBy");
    }
}

class PreservedGuiFile final: public Base::Persistence
{
public:
    explicit PreservedGuiFile(std::string data)
        : data(std::move(data))
    {}

    unsigned int getMemSize() const override
    {
        return static_cast<unsigned int>(data.size());
    }
    void Save(Base::Writer&) const override
    {}
    void Restore(Base::XMLReader&) override
    {}
    void SaveDocFile(Base::Writer& writer) const override
    {
        writer.Stream().write(data.data(), static_cast<std::streamsize>(data.size()));
    }

private:
    std::string data;
};

bool readArchiveEntry(zipios::ZipFile& archive,
                      const zipios::ConstEntryPointer& entry,
                      std::string& data)
{
    std::unique_ptr<std::istream> stream(archive.getInputStream(entry));
    if (!stream) {
        return false;
    }
    data.assign(std::istreambuf_iterator<char>(*stream), std::istreambuf_iterator<char>());
    return !stream->bad();
}

void collectGuiFileReferences(const boost::property_tree::ptree& node,
                              std::set<std::string>& files)
{
    for (const auto& [key, child] : node) {
        if (key == "<xmlattr>") {
            for (const auto& [attribute, value] : child) {
                if (attribute == "file") {
                    const std::string file = value.get_value<std::string>();
                    if (!file.empty()) {
                        files.insert(file);
                    }
                }
            }
        }
        else {
            collectGuiFileReferences(child, files);
        }
    }
}

void collectGuiFileReferences(const std::string& xml, std::set<std::string>& files)
{
    boost::property_tree::ptree tree;
    std::istringstream stream(xml);
    boost::property_tree::read_xml(stream, tree);
    collectGuiFileReferences(tree, files);
}

bool filterGuiDocumentForExistingObjects(const std::string& xml,
                                         const App::Document& document,
                                         std::string& filteredXml,
                                         std::string& error)
{
    const std::string dataTag = "<ViewProviderData";
    const std::string closeTag = "</ViewProvider>";
    const auto dataPos = xml.find(dataTag);
    if (dataPos == std::string::npos) {
        filteredXml = xml;
        return true;
    }
    const auto dataTagEnd = xml.find('>', dataPos);
    if (dataTagEnd == std::string::npos) {
        error = "GuiDocument.xml is malformed: unterminated ViewProviderData start tag";
        return false;
    }
    const auto dataEnd = xml.find("</ViewProviderData>", dataTagEnd);
    if (dataEnd == std::string::npos) {
        error = "GuiDocument.xml is malformed: missing ViewProviderData end tag";
        return false;
    }

    std::vector<std::pair<std::string::size_type, std::string::size_type>> removals;
    auto vpPos = xml.find("<ViewProvider ", dataTagEnd + 1);
    int kept = 0;
    while (vpPos != std::string::npos && vpPos < dataEnd) {
        const auto tagEnd = xml.find('>', vpPos);
        const auto nameAttr = xml.find("name=\"", vpPos);
        const auto nameStart = nameAttr == std::string::npos ? nameAttr : nameAttr + 6;
        const auto nameEnd = nameStart == std::string::npos ? nameStart : xml.find('"', nameStart);
        if (tagEnd >= dataEnd || nameStart == std::string::npos || nameEnd == std::string::npos
            || nameStart > tagEnd || nameEnd > tagEnd) {
            error = "GuiDocument.xml is malformed: invalid ViewProvider start tag";
            return false;
        }
        const auto closePos = xml.find(closeTag, tagEnd);
        if (closePos == std::string::npos || closePos >= dataEnd) {
            error = "GuiDocument.xml is malformed: unterminated ViewProvider element";
            return false;
        }
        const auto blockEnd = closePos + closeTag.size();
        const std::string name = xml.substr(nameStart, nameEnd - nameStart);
        if (document.getObject(name.c_str())) {
            ++kept;
        }
        else {
            removals.emplace_back(vpPos, blockEnd);
        }
        vpPos = xml.find("<ViewProvider ", blockEnd);
    }

    if (removals.empty()) {
        filteredXml = xml;
        return true;
    }

    const auto countAttr = xml.find("Count=\"", dataPos);
    if (countAttr == std::string::npos || countAttr > dataTagEnd) {
        error = "GuiDocument.xml is malformed: ViewProviderData has no Count attribute";
        return false;
    }
    const auto countStart = countAttr + 7;
    const auto countEnd = xml.find('"', countStart);
    if (countEnd == std::string::npos || countEnd > dataTagEnd) {
        error = "GuiDocument.xml is malformed: unterminated ViewProviderData Count attribute";
        return false;
    }

    std::string result;
    result.reserve(xml.size());
    std::string::size_type cursor = 0;
    for (const auto& [removeStart, removeEnd] : removals) {
        result.append(xml, cursor, removeStart - cursor);
        cursor = removeEnd;
    }
    result.append(xml, cursor, xml.size() - cursor);
    result.replace(countStart, countEnd - countStart, std::to_string(kept));
    filteredXml = std::move(result);
    return true;
}

void appendGuiPreservationWarning(const App::Document& document,
                                  const std::string& reason,
                                  std::vector<std::string>& warnings)
{
    std::string message = "Cannot preserve GUI display data (GuiDocument.xml) of document '"
        + std::string(document.Label.getStrValue()) + "': " + reason
        + ". Colors, transparency and visibility will be lost in the saved file.";
    Base::Console().warning("{}\n", message);
    warnings.push_back(std::move(message));
}

void preserveGuiDocumentData(const App::Document& document,
                             Base::Writer& writer,
                             const std::string& sourcePath,
                             std::vector<std::unique_ptr<PreservedGuiFile>>& storage,
                             std::vector<std::string>& warnings)
{
    if (writer.hasFile("GuiDocument.xml") || sourcePath.empty()) {
        return;
    }

    const auto fail = [&](const std::string& reason) {
        appendGuiPreservationWarning(document, reason, warnings);
    };

    Base::FileInfo sourceInfo(sourcePath.c_str());
    if (!sourceInfo.exists()) {
        fail("source file '" + sourcePath + "' is not available");
        return;
    }

    try {
        zipios::ZipFile archive(sourcePath);
        zipios::ConstEntryPointer guiEntry = archive.getEntry("GuiDocument.xml");
        if (!guiEntry || !guiEntry->isValid()) {
            return;
        }
        std::string guiXml;
        if (!readArchiveEntry(archive, guiEntry, guiXml)) {
            fail("GuiDocument.xml could not be read from the source archive");
            return;
        }

        std::string filteredXml;
        std::string filterError;
        if (!filterGuiDocumentForExistingObjects(guiXml, document, filteredXml, filterError)) {
            fail(filterError);
            return;
        }

        std::map<std::string, std::string> files;
        files.emplace("GuiDocument.xml", filteredXml);

        std::set<std::string> referenced;
        try {
            collectGuiFileReferences(filteredXml, referenced);
        }
        catch (const std::exception& exception) {
            fail(std::string("GuiDocument.xml is not valid XML: ") + exception.what());
            return;
        }

        for (const auto& name : referenced) {
            if (name == "Document.xml" || name == "GuiDocument.xml") {
                fail("GuiDocument.xml references the reserved archive entry '" + name + "'");
                return;
            }
            zipios::ConstEntryPointer entry = archive.getEntry(name);
            if (!entry || !entry->isValid()) {
                fail("referenced file '" + name + "' is missing from the source archive");
                return;
            }
            std::string data;
            if (!readArchiveEntry(archive, entry, data)) {
                fail("referenced file '" + name + "' could not be read from the source archive");
                return;
            }
            files.emplace(name, std::move(data));
        }

        zipios::ConstEntryPointer thumbnail = archive.getEntry("thumbnails/Thumbnail.png");
        if (thumbnail && thumbnail->isValid()) {
            std::string data;
            if (!readArchiveEntry(archive, thumbnail, data)) {
                fail("thumbnail 'thumbnails/Thumbnail.png' could not be read from the source archive");
                return;
            }
            files.emplace("thumbnails/Thumbnail.png", std::move(data));
        }

        for (const auto& [name, data] : files) {
            if (writer.hasFile(name)) {
                fail("archive entry '" + name + "' is already being written by the document");
                return;
            }
        }

        for (auto& [name, data] : files) {
            auto raw = std::make_unique<PreservedGuiFile>(std::move(data));
            writer.addFile(name.c_str(), raw.get());
            storage.push_back(std::move(raw));
        }
    }
    catch (const std::exception& exception) {
        fail(std::string("source archive '") + sourcePath + "' could not be read: "
             + exception.what());
    }
}

}  // namespace

namespace App
{

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
void Internal::setDocumentPostDurableSaveCheckpointHookForTesting(
    const DocumentPostDurableSaveCheckpointHook hook) noexcept
{
    postDurableSaveCheckpointHook.store(hook, std::memory_order_release);
}

void Internal::setDocumentRecomputeTeardownListCaptureHookForTesting(
    const DocumentRecomputeTeardownListCaptureHook hook) noexcept
{
    recomputeTeardownListCaptureHook.store(hook, std::memory_order_release);
}
#endif

static bool globalIsRestoring;
static bool globalIsRelabeling;

DocumentP::DocumentP()
    : writerGate(std::make_shared<DocumentWriterGate>())
{
    static std::random_device rd;
    static std::mt19937 rgen(rd());
    static std::uniform_int_distribution<> rdist(0, 5000);
    // Set some random offset to reduce likelihood of ID collision when
    // copying shape from other document. It is probably better to randomize
    // on each object ID.
    lastObjectId = rdist(rgen);
    StatusBits.set((size_t)Document::Closable, true);
    StatusBits.set((size_t)Document::KeepTrailingDigits, true);
    StatusBits.set((size_t)Document::Restoring, false);
}

}  // namespace App

PROPERTY_SOURCE(App::Document, App::PropertyContainer)

bool Document::testStatus(const Status pos) const
{
    return d->StatusBits.test(static_cast<size_t>(pos));
}

std::atomic<std::uint64_t> nextCollaborationObjectIdentity {1};

std::uint64_t allocateCollaborationObjectIdentity()
{
    auto candidate = nextCollaborationObjectIdentity.load(std::memory_order_relaxed);
    while (true) {
        if (candidate == 0 || candidate == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("collaboration object identity space exhausted");
        }
        if (nextCollaborationObjectIdentity.compare_exchange_weak(
                candidate,
                candidate + 1,
                std::memory_order_relaxed,
                std::memory_order_relaxed)) {
            return candidate;
        }
    }
}

DocumentIdentity Document::collaborationIdentity() const
{
    const auto identity = GetApplication().collaborationRegistry().identity(*this);
    if (!identity) {
        throw Base::RuntimeError("Document is not registered for collaboration");
    }
    return *identity;
}

DocumentRevisionIndex& Document::collaborationRevisions()
{
    return d->collaborationRevisions;
}

const DocumentRevisionIndex& Document::collaborationRevisions() const
{
    return d->collaborationRevisions;
}

DocumentCollaborationService& Document::collaborationService()
{
    if (!d->collaborationService) {
        d->collaborationService.reset(new DocumentCollaborationService(*this));
    }
    return *d->collaborationService;
}

bool Document::collaborationCloseAdmissionActive() const noexcept
{
    if (atomicPresentationMutationAdmissionHeldFor(*this)) {
        return true;
    }
    if (!d->collaborationService) {
        return false;
    }
    return d->collaborationService->closeAdmissionActive();
}

DocumentRecomputeCoordinator& Document::recomputeCoordinator()
{
    return *d->recomputeCoordinator;
}

const DocumentRecomputeCoordinator& Document::recomputeCoordinator() const
{
    return *d->recomputeCoordinator;
}

bool Document::collaborationRevisionPublicationSuppressed() const
{
    return d->suppressCollaborationRevisionPublication;
}

bool Document::collaborationRevisionPublicationSuppressed(
    const PropertyContainer* container) const
{
    if (collaborationRevisionPublicationSuppressed()) {
        return true;
    }
    const auto* object = dynamic_cast<const DocumentObject*>(container);
    return object
        && (!object->isAttachedToDocument() || object->getDocument() != this
            || !containsObject(object)
            || d->collaborationInitializationSuppression.contains(object));
}

bool Document::collaborationRevisionPublicationSuppressed(const Property* property) const
{
    return !property || d->collaborationPropertyPublicationSuppression.contains(property)
        || collaborationRevisionPublicationSuppressed(property->getContainer());
}

void Document::beginCollaborationAtomicPresentationAudit(
    std::vector<CollaborationAtomicPresentationWrite> allowedWrites)
{
    beginCollaborationAtomicPresentationAuditImpl(
        std::move(allowedWrites), false, false);
}

void Document::beginCollaborationPreparedAtomicPresentationAudit(
    std::vector<CollaborationAtomicPresentationWrite> allowedWrites)
{
    beginCollaborationAtomicPresentationAuditImpl(
        std::move(allowedWrites), false, true);
}

void Document::beginCollaborationAtomicPresentationAuditImpl(
    std::vector<CollaborationAtomicPresentationWrite> allowedWrites,
    bool readOnly,
    bool preparedOwner)
{
    const bool readOnlyPostconditionAudit = readOnly && !preparedOwner;
    const bool guiThreadLegacyAudit =
        !preparedOwner && DocumentWouldBlock::isGuiThread();
    if (!readOnlyPostconditionAudit && !guiThreadLegacyAudit
        && !isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "atomic presentation mutation audit requires the document owner thread");
    }
    if (d->collaborationAtomicPresentationAuditActive) {
        throw Base::RuntimeError("atomic presentation mutation audit is already active");
    }
    std::sort(allowedWrites.begin(), allowedWrites.end());
    allowedWrites.erase(std::unique(allowedWrites.begin(), allowedWrites.end()),
                        allowedWrites.end());
    d->collaborationAtomicPresentationAllowedWrites = std::move(allowedWrites);
    d->collaborationAtomicPresentationAuditViolated.store(false,
                                                          std::memory_order_release);
    d->collaborationAtomicPresentationAuditReadOnly = readOnly;
    d->collaborationAtomicPresentationAuditPreparedOwner = preparedOwner;
    d->collaborationAtomicPresentationAuditActive = true;
    try {
        if (preparedOwner) {
            CollaborationPreparedMutationTargetAccess::begin(*this, readOnly);
        }
        else if (readOnly) {
            beginCollaborationReadOnlyMutationTarget(*this);
        }
        else {
            beginAtomicPresentationMutationTarget(*this);
        }
    }
    catch (...) {
        d->collaborationAtomicPresentationAuditActive = false;
        d->collaborationAtomicPresentationAuditReadOnly = false;
        d->collaborationAtomicPresentationAuditPreparedOwner = false;
        d->collaborationAtomicPresentationAllowedWrites.clear();
        throw;
    }
}

ResilientMainThreadSignal<void(const Document&)>&
Document::signalFileChangeStateChanged()
{
    return d->signalFileChangeStateChanged;
}

ResilientMainThreadSignal<void(const Document&, const DocumentSaveOutcome&)>&
Document::signalSaveOutcome()
{
    return d->signalSaveOutcome;
}

void Document::beginCollaborationReadOnlyPostconditionAudit()
{
    beginCollaborationAtomicPresentationAuditImpl({}, true, false);
}

void Document::beginCollaborationPreparedReadOnlyPostconditionAudit()
{
    beginCollaborationAtomicPresentationAuditImpl({}, true, true);
}

void Document::noteCollaborationReadOnlyMutationAttempt() noexcept
{
    // The process-wide admission has already established a read-only phase.
    // A rejected joined worker can arrive here, so do not inspect the
    // owner-thread-only audit flags and publish the violation atomically.
    d->collaborationAtomicPresentationAuditViolated.store(true,
                                                          std::memory_order_release);
}

void Document::recordCollaborationAtomicPresentationEffects(
    const std::vector<DocumentRevisionPublicationRequest>& effects,
    const Property* property) noexcept
{
    if (!d->collaborationAtomicPresentationAuditActive) {
        return;
    }
    if (!effects.empty() || !property) {
        d->collaborationAtomicPresentationAuditViolated = true;
        return;
    }

    try {
        const auto* object = dynamic_cast<const DocumentObject*>(property->getContainer());
        const char* propertyName = property->getName();
        if (!object || object->getDocument() != this || !containsObject(object)
            || !propertyName || *propertyName == '\0') {
            d->collaborationAtomicPresentationAuditViolated = true;
            return;
        }
        const CollaborationAtomicPresentationWrite observed {
            collaborationObjectIdentity(*object), propertyName};
        if (!std::binary_search(d->collaborationAtomicPresentationAllowedWrites.begin(),
                                d->collaborationAtomicPresentationAllowedWrites.end(),
                                observed)) {
            d->collaborationAtomicPresentationAuditViolated = true;
        }
    }
    catch (...) {
        d->collaborationAtomicPresentationAuditViolated = true;
    }
}

void Document::recordCollaborationObservedStructuralEffects(
    const std::vector<DocumentRevisionPublicationRequest>& effects)
{
    if (!d->collaborationCompatibilityStructuralMutationGranted
        && !d->collaborationSpreadsheetRecomputeSchemaObject
        && !d->collaborationSpreadsheetDerivedCache) {
        return;
    }
    d->collaborationObservedStructuralEffects.insert(
        d->collaborationObservedStructuralEffects.end(), effects.begin(), effects.end());
}

void Document::recordCollaborationObservedStructuralMutation(
    const PropertyContainer& container)
{
    std::vector<DocumentRevisionPublicationRequest> effects {
        {DocumentRevisionKey::unknownModelMutation(), std::nullopt},
    };
    if (const auto* object = dynamic_cast<const DocumentObject*>(&container)) {
        const std::string subject = object->getNameInDocument();
        effects.push_back(
            {DocumentRevisionKey::objectStructure(subject),
             collaborationObjectIdentity(*object)});
    }
    else {
        effects.push_back({DocumentRevisionKey::documentStructure(), std::nullopt});
    }
    recordCollaborationObservedStructuralEffects(effects);
}

bool Document::collaborationAtomicPresentationAuditViolated() const noexcept
{
    return d->collaborationAtomicPresentationAuditActive
        && d->collaborationAtomicPresentationAuditViolated.load(
            std::memory_order_acquire);
}

void Document::endCollaborationAtomicPresentationAudit() noexcept
{
    if (!isCollaborationOwnerThread()) {
        if (d->collaborationAtomicPresentationAuditActive
            && !d->collaborationAtomicPresentationAuditPreparedOwner) {
            endCollaborationAtomicPresentationAuditImpl(false);
            return;
        }
        noteCollaborationReadOnlyMutationAttempt();
        return;
    }
    if (d->collaborationAtomicPresentationAuditActive
        && d->collaborationAtomicPresentationAuditPreparedOwner) {
        // The ABI-preserved public end function does not own a prepared
        // coordinator/service audit. A hostile callback therefore cannot
        // release either its read-only fence or process target.
        if (d->collaborationAtomicPresentationAuditReadOnly) {
            noteCollaborationReadOnlyMutationAttempt();
        }
        return;
    }
    endCollaborationAtomicPresentationAuditImpl(false);
}

void Document::endCollaborationPreparedAtomicPresentationAudit() noexcept
{
    endCollaborationAtomicPresentationAuditImpl(true);
}

void Document::endCollaborationAtomicPresentationAuditImpl(
    bool preparedOwner) noexcept
{
    if (!d->collaborationAtomicPresentationAuditActive
        || d->collaborationAtomicPresentationAuditPreparedOwner != preparedOwner) {
        return;
    }
    if (preparedOwner) {
        CollaborationPreparedMutationTargetAccess::end(
            *this, d->collaborationAtomicPresentationAuditReadOnly);
    }
    else if (d->collaborationAtomicPresentationAuditReadOnly) {
        endCollaborationReadOnlyMutationTarget(*this);
    }
    else {
        endAtomicPresentationMutationTarget(*this);
    }
    d->collaborationAtomicPresentationAuditActive = false;
    d->collaborationAtomicPresentationAuditViolated.store(false,
                                                          std::memory_order_release);
    d->collaborationAtomicPresentationAuditReadOnly = false;
    d->collaborationAtomicPresentationAuditPreparedOwner = false;
    d->collaborationAtomicPresentationAllowedWrites.clear();
}

std::string Document::collaborationObjectIdentity(const DocumentObject& object) const
{
    const auto found = d->collaborationObjectIdentities.find(&object);
    if (found == d->collaborationObjectIdentities.end()) {
        throw Base::RuntimeError("Document object has no collaboration identity");
    }
    return std::to_string(found->second);
}

bool Document::collaborationTransactionOwnsNewObject(
    const DocumentObject& object) const noexcept
{
    try {
        return Internal::CollaborationStructuralMutationRecorder::
            isTransactionOwnedNewObject(*this, object);
    }
    catch (...) {
        return false;
    }
}

void Document::publishCollaborationMutation(const PropertyContainer& container, bool structural)
{
    std::vector<DocumentRevisionPublicationRequest> changes {
        {DocumentRevisionKey::unknownModelMutation(), std::nullopt},
    };
    if (const auto* object = dynamic_cast<const DocumentObject*>(&container)) {
        const std::string subject = object->getNameInDocument();
        const std::string stableObjectIdentity = collaborationObjectIdentity(*object);
        changes.push_back(
            {structural ? DocumentRevisionKey::objectStructure(subject)
                        : DocumentRevisionKey::objectModel(subject),
             stableObjectIdentity});
    }
    else if (structural) {
        changes.push_back({DocumentRevisionKey::documentStructure(), std::nullopt});
    }
    recordCollaborationAtomicPresentationEffects(changes);
    if (collaborationRevisionPublicationSuppressed(&container)) {
        return;
    }
    static_cast<void>(d->collaborationRevisions.publish(changes));
}

void Document::setCollaborationRevisionPublicationSuppressed(bool suppressed) noexcept
{
    d->suppressCollaborationRevisionPublication = suppressed;
}

std::recursive_mutex& Document::collaborationCommitMutex() noexcept
{
    return d->collaborationCommitMutex;
}

void Document::bindCollaborationOwnerThread(const std::thread::id threadId) noexcept
{
    d->collaborationOwnerThread = threadId;
}

bool Document::isCollaborationOwnerThread() const noexcept
{
    return std::this_thread::get_id() == d->collaborationOwnerThread;
}

DocumentHandle Document::executionHandle() const
{
    if (d->executionLane) {
        return d->executionLane->handle();
    }
    if (const auto identity = d->collaborationRevisions.documentIdentity()) {
        return DocumentHandle(*identity);
    }
    return DocumentHandle {};
}

DocumentExecutionLane* Document::executionLane() noexcept
{
    return d->executionLane.get();
}

const DocumentExecutionLane* Document::executionLane() const noexcept
{
    return d->executionLane.get();
}

void Document::startExecutionLane(DocumentRevisionIdentityBinding identity)
{
    if (d->executionLane) {
        return;
    }
    d->executionLane = DocumentExecutionLane::create(*this, identity);
}

void Document::shutdownExecutionLane()
{
    if (!d->executionLane) {
        return;
    }
    d->executionLane->markOwnerDocumentDestroyed();
    d->executionLane->requestShutdown("document closing");
    if (d->executionLane->isOwnerThread()) {
        // The lane thread closes the document; it keeps itself alive until
        // executeActiveCommand returns and must not destroy itself here.
        return;
    }
    // Never join the lane on the GUI thread — that would stall painting.
    if (DocumentWouldBlock::isGuiThread()) {
        // Keep the shared_ptr alive via the lane's self-pin until the owner
        // thread exits; drop the Document-owned reference without joining.
        d->executionLane->detachThread();
        d->executionLane.reset();
        return;
    }
    d->executionLane->joinThread();
    d->executionLane.reset();
}

bool Document::collaborationNotificationsReplaying() const noexcept
{
    return d->collaborationReplayingNotifications.load(std::memory_order_acquire);
}

bool Document::collaborationStableReadBoundaryBlocked() const noexcept
{
    return d->collaborationCommitNotificationBarrier
        || d->collaborationReplayingNotifications || hasPendingTransaction()
        || transacting() || getBookedTransactionID() != 0 || isTransactionLocked()
        || d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0
        || d->pendingRemovalProcessing.load(std::memory_order_acquire)
        || !d->pendingRemove.empty();
}

bool Document::collaborationStableReadBlocked() const noexcept
{
    return collaborationStableReadBoundaryBlocked() || mustExecute();
}

std::unique_lock<std::recursive_mutex> Document::tryAcquireRecomputeSourceLock()
{
    std::unique_lock lock(collaborationCommitMutex(), std::try_to_lock);
    if (!lock.owns_lock()
        || collaborationIdentity().state != DocumentLifecycleState::Live
        || testStatus(Document::Recomputing)
        || testStatus(Document::Restoring)
        || testStatus(Document::Importing)) {
        return {};
    }
    return lock;
}

bool Document::recomputeSourceReadBlocked() const
{
    return collaborationStableReadBoundaryBlocked() || recomputeDependencyGraphTouched();
}

bool Document::collaborationRecomputeCaptureBlocked() const noexcept
{
    const bool foreignMutationBoundary = d->collaborationCommitNotificationBarrier
        || hasPendingTransaction() || transacting() || getBookedTransactionID() != 0
        || isTransactionLocked();
    return (foreignMutationBoundary && !d->collaborationDerivedRecomputeGranted)
        || d->collaborationReplayingNotifications
        || d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0
        || d->pendingRemovalProcessing.load(std::memory_order_acquire)
        || !d->pendingRemove.empty();
}

bool Document::collaborationNestedRecomputeCaptureBlocked() const noexcept
{
    // As above, minus the caller's own transaction. An open or merely booked
    // undo transaction is how every GUI command groups its edits; treating it
    // as a foreign mutation boundary refused the preparation behind every
    // recompute inside one and made those recomputes silent no-ops. A recompute
    // commits in a nested transaction of its own, so it can still roll back
    // exactly its own work, and the revision fence -- not the absence of a
    // transaction -- is what protects a capture from anything committed
    // meanwhile. A transaction being applied or rolled back still blocks.
    const bool foreignMutationBoundary = d->collaborationCommitNotificationBarrier
        || transacting() || isTransactionLocked();
    return (foreignMutationBoundary && !d->collaborationDerivedRecomputeGranted)
        || d->collaborationReplayingNotifications
        || d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0
        || d->pendingRemovalProcessing.load(std::memory_order_acquire)
        || !d->pendingRemove.empty();
}

bool Document::collaborationLifecycleMutationBlocked() const noexcept
{
    return d->collaborationLifecycleMutationBlockDepth.load(std::memory_order_acquire) != 0;
}

Document::ModelReadScope::ModelReadScope(Document& document, const char* busyMessage)
    : document(document)
    , commitLock(document.collaborationCommitMutex(), std::try_to_lock)
{
    if (!commitLock.owns_lock()) {
        throw Base::RuntimeError(busyMessage);
    }
    document.beginCollaborationStableReadCapture();
}

Document::ModelReadScope::~ModelReadScope()
{
    document.finishCollaborationStableReadCapture();
}

void Document::beginCollaborationStableReadCapture()
{
    const auto previous =
        d->collaborationLifecycleMutationBlockDepth.fetch_add(1, std::memory_order_acq_rel);
    if (previous == std::numeric_limits<unsigned int>::max()) {
        d->collaborationLifecycleMutationBlockDepth.fetch_sub(1, std::memory_order_release);
        throw Base::RuntimeError("collaboration stable-read capture depth overflow");
    }
}

void Document::finishCollaborationStableReadCapture() noexcept
{
    const auto previous =
        d->collaborationLifecycleMutationBlockDepth.fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 0) {
        d->collaborationLifecycleMutationBlockDepth.fetch_add(1, std::memory_order_release);
        FC_ERR("Collaboration stable-read capture depth underflow");
    }
}

bool Document::collaborationCommitPoisoned() const noexcept
{
    return d->collaborationCommitPoisoned;
}

const char* Document::collaborationCommitPoisonDiagnostic() const noexcept
{
    return d->collaborationCommitPoisonDiagnostic.data();
}

void Document::poisonCollaborationCommit(const char* diagnostic) noexcept
{
    d->collaborationCommitPoisoned = true;
    std::snprintf(d->collaborationCommitPoisonDiagnostic.data(),
                  d->collaborationCommitPoisonDiagnostic.size(),
                  "%s",
                  diagnostic ? diagnostic : "collaboration rollback was incomplete");
}

void Document::ensureCollaborationStructuralMutationAllowed(
    CollaborationStructuralMutationKind kind,
    const char* mutation) const
{
    ScopedDocumentMutation::check(*this);
    if (d->collaborationSpreadsheetDerivedCache) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet derived cache authority");
    }
    if (d->collaborationSpreadsheetCellClear) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet cell-clear authority");
    }
    enforceAtomicPresentationMutationTarget(*this);
    if (d->rollback) {
        return;
    }
    if (d->collaborationAtomicPresentationAuditActive) {
        throw Base::RuntimeError(
            "object and dynamic-property structure changes are unavailable during an atomic presentation audit");
    }
    const bool applyGrantableKind = kind == CollaborationStructuralMutationKind::Object
        || kind == CollaborationStructuralMutationKind::DynamicPropertyOnNewObject;
    const bool applyGrant = applyGrantableKind
        && d->collaborationCompatibilityStructuralMutationGranted
        && isCollaborationOwnerThread()
        && d->collaborationCommitNotificationBarrier
        && d->activeUndoTransaction
        && d->suppressCollaborationRevisionPublication
        && d->collaborationLifecycleMutationBlockDepth.load(std::memory_order_acquire) == 1
        && !d->collaborationAtomicPresentationAuditActive
        && !d->collaborationCommitPoisoned
        && !d->collaborationReplayingNotifications.load(std::memory_order_acquire);
    // The coordinator's authoritative recompute is the same controlled
    // boundary as the compatibility callback above -- owner thread, commit
    // notification barrier, an open undo transaction, revision publication
    // suppressed -- differing only in which operation is running. A feature's
    // own execute() republishing which of its inputs currently apply is
    // ordinary recompute output, and it reaches this gate only because the
    // coordinator now runs execute() here instead of in a detached process.
    // The recorder decides *which* mutations qualify; this only says the
    // recompute boundary may grant them at all.
    const bool recomputeGrant = applyGrantableKind
        && testStatus(Document::Recomputing)
        && isCollaborationOwnerThread()
        && d->collaborationCommitNotificationBarrier
        && d->activeUndoTransaction
        && d->suppressCollaborationRevisionPublication
        && !d->collaborationAtomicPresentationAuditActive
        && !d->collaborationCommitPoisoned
        && !d->collaborationReplayingNotifications;
    if ((d->collaborationCommitNotificationBarrier
         || collaborationLifecycleMutationBlocked())
        && !applyGrant && !recomputeGrant) {
        const char* kindName = "Unknown";
        switch (kind) {
            case CollaborationStructuralMutationKind::Restricted:
                kindName = "Restricted";
                break;
            case CollaborationStructuralMutationKind::Object:
                kindName = "Object";
                break;
            case CollaborationStructuralMutationKind::DynamicPropertyOnNewObject:
                kindName = "DynamicPropertyOnNewObject";
                break;
        }
        std::stringstream message;
        message << "object and dynamic-property structure changes are unavailable "
                   "across a collaboration stable boundary (kind="
                << kindName << ")";
        if (mutation && *mutation) {
            message << " (mutation=" << mutation << ")";
        }
        throw Base::RuntimeError(message.str());
    }
}

void Document::ensureCollaborationDynamicPropertyMutationAllowed(
    const DocumentObject& object,
    short propertyType) const
{
    if (d->collaborationSpreadsheetDerivedCache) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet derived cache authority");
    }
    if (d->collaborationSpreadsheetCellClear) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet cell-clear authority");
    }
    const bool spreadsheetTransientSchema =
        d->collaborationSpreadsheetRecomputeSchemaObject == &object
        && (propertyType & Prop_NoPersist) != 0;
    if (spreadsheetTransientSchema) {
        return;
    }

    const bool deferredNewObject = std::ranges::any_of(
        d->collaborationDeferredNotifications,
        [&object](const CollaborationDeferredNotification& notification) {
            return notification.kind == CollaborationDeferredNotificationKind::NewObject
                && notification.object == &object;
        });
    // A feature's execute() may create the caches it publishes as recompute
    // output -- SubShapeBinder's Cache_* transformation matrices, an Arch
    // component's link property overrides. The coordinator runs execute() on
    // the owner thread inside the commit boundary, so those additions reach
    // this gate instead of being discarded in a detached worker. Keyed as
    // narrowly as the recorder's executeOwnedStatus grant: the object the
    // coordinator is currently executing, adding a property to itself.
    const bool executeOwnedDynamicProperty = object.testStatus(ObjectStatus::Recompute);
    const bool newStructuralObject = d->collaborationNewObjectStructuralSetup.contains(&object)
        || d->collaborationImportNewObjects.contains(&object) || deferredNewObject;
    auto kind = CollaborationStructuralMutationKind::Restricted;
    if (newStructuralObject) {
        kind = CollaborationStructuralMutationKind::DynamicPropertyOnNewObject;
    }
    else if (executeOwnedDynamicProperty) {
        kind = CollaborationStructuralMutationKind::Object;
    }
    const char* objectName = object.getNameInDocument();
    std::string mutation = "addDynamicProperty on ";
    mutation += (objectName && *objectName) ? objectName : "<unnamed>";
    ensureCollaborationStructuralMutationAllowed(kind, mutation.c_str());
}

void Document::ensureCollaborationDynamicPropertyRemovalAllowed(
    const DocumentObject& object,
    const Property* property) const
{
    if (d->collaborationSpreadsheetDerivedCache) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet derived cache authority");
    }
    if (d->collaborationSpreadsheetCellClear) {
        throw Base::RuntimeError("schema callbacks cannot borrow spreadsheet cell-clear authority");
    }
    const bool spreadsheetTransientSchema = property
        && d->collaborationSpreadsheetRecomputeSchemaObject == &object
        && (property->getType() & Prop_NoPersist) != 0;
    if (spreadsheetTransientSchema) {
        return;
    }
    const bool deferredNewObject = std::ranges::any_of(
        d->collaborationDeferredNotifications,
        [&object](const CollaborationDeferredNotification& notification) {
            return notification.kind == CollaborationDeferredNotificationKind::NewObject
                && notification.object == &object;
        });
    // The same execute-owned grant as the addition above: a feature's own
    // execute() retiring a cache it published, keyed on the object the
    // coordinator is currently executing. removeDynamicProperty() looked the
    // property up on this object, so it is provably the object's own.
    const bool executeOwnedDynamicProperty = object.testStatus(ObjectStatus::Recompute);
    const bool newStructuralObject = d->collaborationNewObjectStructuralSetup.contains(&object)
        || d->collaborationImportNewObjects.contains(&object) || deferredNewObject;
    auto kind = CollaborationStructuralMutationKind::Restricted;
    if (newStructuralObject) {
        kind = CollaborationStructuralMutationKind::DynamicPropertyOnNewObject;
    }
    else if (executeOwnedDynamicProperty) {
        kind = CollaborationStructuralMutationKind::Object;
    }
    const char* objectName = object.getNameInDocument();
    std::string mutation = "removeDynamicProperty on ";
    mutation += (objectName && *objectName) ? objectName : "<unnamed>";
    if (property) {
        const char* propertyName = property->getName();
        if (propertyName && *propertyName) {
            mutation += ".";
            mutation += propertyName;
        }
    }
    ensureCollaborationStructuralMutationAllowed(kind, mutation.c_str());
}

Document::CollaborationSpreadsheetRecomputeSchemaScope::
    CollaborationSpreadsheetRecomputeSchemaScope(
        Document* document,
        DocumentObject& object)
    : _document(document)
{
    if (!document || !document->d->collaborationCommitNotificationBarrier) {
        _document = nullptr;
        return;
    }

    auto& state = *document->d;
    const bool authoritativeCommitRecompute = state.activeUndoTransaction
        && state.suppressCollaborationRevisionPublication;
    // After a failed commit is rolled back, the coordinator re-executes the
    // restored sheet to prove it is clean; that runs outside the transaction.
    const bool rollbackVerification = state.collaborationRollbackVerification;
    if (!document->isCollaborationOwnerThread()
        || (!document->testStatus(Document::Recomputing) && !rollbackVerification)
        || state.collaborationCompatibilityStructuralMutationGranted
        || state.collaborationReplayingNotifications
        || state.collaborationCommitPoisoned
        || object.getDocument() != document
        || !document->containsObject(&object)
        || !(authoritativeCommitRecompute || rollbackVerification)) {
        throw Base::RuntimeError(
            "spreadsheet transient schema requires the authoritative collaboration recompute");
    }
    if (state.collaborationSpreadsheetRecomputeSchemaObject) {
        throw Base::RuntimeError("spreadsheet transient schema scope is not reentrant");
    }
    state.collaborationSpreadsheetRecomputeSchemaObject = &object;
}

Document::CollaborationSpreadsheetRecomputeSchemaScope::
    ~CollaborationSpreadsheetRecomputeSchemaScope()
{
    if (_document) {
        _document->d->collaborationSpreadsheetRecomputeSchemaObject = nullptr;
    }
}

Document::CollaborationStructuralMutationGrant::CollaborationStructuralMutationGrant(
    Document& document)
    : _document(document)
{
    auto& state = *document.d;
    if (!document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "structural compatibility mutation requires the document owner thread");
    }
    if (!state.collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError(
            "structural compatibility mutation requires the coordinator notification barrier");
    }
    if (!state.activeUndoTransaction) {
        throw Base::RuntimeError(
            "structural compatibility mutation requires the coordinator native transaction");
    }
    if (!state.suppressCollaborationRevisionPublication) {
        throw Base::RuntimeError(
            "structural compatibility mutation requires revision publication suppression");
    }
    if (state.collaborationLifecycleMutationBlockDepth.load(std::memory_order_acquire) != 1) {
        throw Base::RuntimeError(
            "structural compatibility mutation is blocked by a foreign stable read");
    }
    if (state.collaborationAtomicPresentationAuditActive) {
        throw Base::RuntimeError(
            "structural compatibility mutation is unavailable during an atomic presentation audit");
    }
    if (state.collaborationCommitPoisoned) {
        throw Base::RuntimeError(
            "structural compatibility mutation is unavailable on a poisoned document");
    }
    if (state.collaborationCompatibilityStructuralMutationGranted) {
        throw Base::RuntimeError("structural compatibility mutation grant is not reentrant");
    }
    if (state.collaborationReplayingNotifications.load(std::memory_order_acquire)) {
        throw Base::RuntimeError(
            "structural compatibility mutation is unavailable while notifications replay");
    }
    if (state.rollback) {
        throw Base::RuntimeError(
            "structural compatibility mutation cannot begin during rollback");
    }
    state.collaborationCompatibilityStructuralMutationGranted = true;
}

Document::CollaborationStructuralMutationGrant::~CollaborationStructuralMutationGrant()
{
    _document.d->collaborationImportNewObjects.clear();
    _document.d->collaborationCompatibilityStructuralMutationGranted = false;
}

namespace
{
thread_local Document::PropertyMutationFrameGuard* activePropertyMutationFrameHead = nullptr;
}

Document::PropertyMutationFrameGuard::PropertyMutationFrameGuard(Document* document) noexcept
    : _document(document)
{
    if (!_document) {
        return;
    }
    _depth = _document->d->propertyMutationFrameDepth;
    _depth->fetch_add(1, std::memory_order_acq_rel);
    _previous = activePropertyMutationFrameHead;
    activePropertyMutationFrameHead = this;
}

Document::PropertyMutationFrameGuard::PropertyMutationFrameGuard(Document& document) noexcept
    : PropertyMutationFrameGuard(&document)
{}

Document::WriterExclusionScope::WriterExclusionScope(Document& document)
{
    _gate = document.d->writerGate;
    std::lock_guard lock(_gate->mutex);
    if (_gate->exclusiveOwner == std::thread::id {} && _gate->activeWriterSpans == 0) {
        _gate->exclusiveOwner = std::this_thread::get_id();
        _acquired = true;
    }
}

Document::WriterExclusionScope::~WriterExclusionScope() noexcept
{
    if (!_acquired) {
        return;
    }
    std::lock_guard lock(_gate->mutex);
    _gate->exclusiveOwner = std::thread::id {};
}

void Document::WriterExclusionScope::transferToCurrentThread() noexcept
{
    std::lock_guard lock(_gate->mutex);
    _gate->exclusiveOwner = std::this_thread::get_id();
}

Document::WriterSpanScope::WriterSpanScope(Document* document)
{
    if (!document) {
        return;
    }
    _gate = document->d->writerGate;
    std::lock_guard lock(_gate->mutex);
    const auto caller = std::this_thread::get_id();
    if (_gate->exclusiveOwner != std::thread::id {} && _gate->exclusiveOwner != caller) {
        throw Base::RuntimeError(
            "document mutation is unavailable while an admitted command is executing");
    }
    ++_gate->activeWriterSpans;
}

Document::WriterSpanScope::WriterSpanScope(Document& document)
    : WriterSpanScope(&document)
{}

Document::WriterSpanScope::~WriterSpanScope() noexcept
{
    if (!_gate) {
        return;
    }
    std::lock_guard lock(_gate->mutex);
    --_gate->activeWriterSpans;
}

Document::PropertyMutationFrameGuard::~PropertyMutationFrameGuard() noexcept
{
    if (!_depth) {
        return;
    }

    if (activePropertyMutationFrameHead == this) {
        activePropertyMutationFrameHead = _previous;
    }
    else {
        for (auto** link = &activePropertyMutationFrameHead; *link != nullptr;
             link = &(*link)->_previous) {
            if (*link == this) {
                *link = _previous;
                break;
            }
        }
    }
    _previous = nullptr;
    _document = nullptr;
    _depth->fetch_sub(1, std::memory_order_release);
}

bool Document::propertyMutationFrameActive() const noexcept
{
    return d->propertyMutationFrameDepth->load(std::memory_order_acquire) != 0;
}

bool Document::propertyMutationFrameActiveOnCurrentThread() const noexcept
{
    for (const auto* node = activePropertyMutationFrameHead; node != nullptr;
         node = node->_previous) {
        if (node->_document == this) {
            return true;
        }
    }
    return false;
}

bool Document::collaborationStableNotificationActive() const noexcept
{
    return d->collaborationStableNotificationDepth.load(std::memory_order_acquire) != 0;
}

bool Document::collaborationPendingRemovalProcessing() const noexcept
{
    return d->pendingRemovalProcessing.load(std::memory_order_acquire);
}

void Document::emitCollaborationBecameStable() const
{
    const auto previous =
        d->collaborationStableNotificationDepth.fetch_add(1, std::memory_order_acq_rel);
    if (previous == std::numeric_limits<unsigned int>::max()) {
        d->collaborationStableNotificationDepth.fetch_sub(1, std::memory_order_release);
        throw Base::RuntimeError("collaboration stable notification depth overflow");
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        d->collaborationStableNotificationDepth.fetch_sub(1, std::memory_order_release);
        notifyDocumentExecutionLaneCloseAdmissionReleased(*this);
    };
    signalBecameStable(*this);
}

Document::CollaborationStructuralMutationGrant
Document::openCollaborationStructuralMutationGrant()
{
    return CollaborationStructuralMutationGrant(*this);
}

Document::CollaborationDeferredRecomputeFence::CollaborationDeferredRecomputeFence(
    Document& document)
    : _document(document)
{
    auto& state = *document.d;
    if (!document.isCollaborationOwnerThread()
        || !state.collaborationCommitNotificationBarrier
        || !state.activeUndoTransaction
        || !state.suppressCollaborationRevisionPublication) {
        throw Base::RuntimeError(
            "deferred recompute fence requires the coordinator commit boundary");
    }
    if (state.collaborationDeferredRecomputeBlocked) {
        throw Base::RuntimeError("deferred recompute fence is not reentrant");
    }
    state.collaborationDeferredRecomputeBlocked = true;
}

Document::CollaborationDeferredRecomputeFence::~CollaborationDeferredRecomputeFence()
{
    _document.d->collaborationDeferredRecomputeBlocked = false;
}

Document::CollaborationDeferredRecomputeFence
Document::openCollaborationDeferredRecomputeFence()
{
    return CollaborationDeferredRecomputeFence(*this);
}

Document::CollaborationDerivedRecomputeGrant::CollaborationDerivedRecomputeGrant(
    Document& document)
    : _document(document)
{
    auto& state = *document.d;
    if (!document.isCollaborationOwnerThread()
        || !state.collaborationCommitNotificationBarrier
        || !state.activeUndoTransaction
        || !state.suppressCollaborationRevisionPublication) {
        throw Base::RuntimeError(
            "derived recompute requires the coordinator commit boundary");
    }
    if (state.collaborationDerivedRecomputeGranted) {
        throw Base::RuntimeError("derived recompute grant is not reentrant");
    }
    if (state.collaborationAtomicPresentationAuditActive
        || state.collaborationCommitPoisoned
        || state.collaborationReplayingNotifications || state.rollback) {
        throw Base::RuntimeError(
            "derived recompute is unavailable in the current coordinator state");
    }
    state.collaborationDerivedRecomputeGranted = true;
}

Document::CollaborationDerivedRecomputeGrant::~CollaborationDerivedRecomputeGrant()
{
    _document.d->collaborationDerivedRecomputeGranted = false;
}

Document::CollaborationDerivedRecomputeGrant
Document::openCollaborationDerivedRecomputeGrant()
{
    return CollaborationDerivedRecomputeGrant(*this);
}

bool Document::collaborationDerivedRecomputeGranted() const noexcept
{
    return d->collaborationDerivedRecomputeGranted;
}

Document::CollaborationRecomputeStableNotificationDeferral::
    CollaborationRecomputeStableNotificationDeferral(Document& document)
    : _document(document)
{
    if (!document.isCollaborationOwnerThread()) {
        throw Base::RuntimeError(
            "recompute stable-notification deferral requires the document owner thread");
    }
    if (document.d->collaborationRecomputeStableNotificationDeferred) {
        throw Base::RuntimeError(
            "recompute stable-notification deferral is not reentrant");
    }
    document.d->collaborationRecomputeStableNotificationDeferred = true;
}

Document::CollaborationRecomputeStableNotificationDeferral::
    ~CollaborationRecomputeStableNotificationDeferral()
{
    _document.d->collaborationRecomputeStableNotificationDeferred = false;
}

Document::CollaborationRecomputeStableNotificationDeferral
Document::openCollaborationRecomputeStableNotificationDeferral()
{
    return CollaborationRecomputeStableNotificationDeferral(*this);
}

bool Document::collaborationStructuralImportDeferralRequired() const noexcept
{
    return d->collaborationCompatibilityStructuralMutationGranted
        && d->collaborationCommitNotificationBarrier;
}

bool Document::collaborationImportBoundaryActive() const noexcept
{
    return d->collaborationCommitNotificationBarrier;
}

Document::CollaborationImportDeferralScope::CollaborationImportDeferralScope(
    Document& document,
    std::shared_ptr<Internal::CollaborationImportReplay> replay)
    : _document(document)
{
    auto& state = *document.d;
    if (!document.collaborationStructuralImportDeferralRequired()) {
        throw Base::RuntimeError(
            "import notification deferral requires an active structural compatibility grant");
    }
    if (state.collaborationImportDeferralActive) {
        throw Base::RuntimeError("collaboration import notification deferral is not reentrant");
    }
    if (!replay) {
        throw Base::RuntimeError("collaboration import notification deferral requires replay state");
    }
    state.collaborationImportNewObjects.clear();
    state.collaborationActiveImportReplay = std::move(replay);
    state.collaborationImportDeferralActive = true;
}

Document::CollaborationImportDeferralScope::~CollaborationImportDeferralScope()
{
    _document.d->collaborationImportNewObjects.clear();
    _document.d->collaborationActiveImportReplay.reset();
    _document.d->collaborationImportDeferralActive = false;
}

Document::CollaborationImportDeferralScope
Document::openCollaborationImportDeferralScope(
    std::shared_ptr<Internal::CollaborationImportReplay> replay)
{
    return CollaborationImportDeferralScope(*this, std::move(replay));
}

std::vector<DocumentRevisionPublicationRequest>
Document::takeCollaborationObservedStructuralEffects()
{
    if (!d->collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError(
            "observed structural effects require the coordinator notification barrier");
    }
    if (d->collaborationCompatibilityStructuralMutationGranted) {
        throw Base::RuntimeError(
            "observed structural effects cannot be taken while the grant is active");
    }
    auto effects = std::move(d->collaborationObservedStructuralEffects);
    d->collaborationObservedStructuralEffects.clear();
    return effects;
}

namespace
{

/// Wait (bounded) for another thread's collaboration notification replay to end.
bool waitForNotificationReplay(const std::atomic<bool>& replaying)
{
    constexpr auto replayWaitLimit = std::chrono::seconds(10);
    constexpr auto serviceSlice = std::chrono::milliseconds(2);
    const bool onMainThread = MainThreadSignalConfig::isMainThread();
    // Replayed observers may need the GIL on the owner thread.
    std::optional<Base::PyGILStateRelease> release;
    if (Py_IsInitialized() && PyGILState_Check()) {
        release.emplace();
    }
    const auto deadline = std::chrono::steady_clock::now() + replayWaitLimit;
    while (replaying.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        if (onMainThread) {
            static_cast<void>(MainThreadSignalConfig::serviceMarshalledTasks(serviceSlice));
        }
        else {
            std::this_thread::sleep_for(serviceSlice);
        }
    }
    return true;
}

}  // namespace

void Document::ensureCollaborationTransactionControlAllowed() const
{
    ScopedDocumentMutation::check(*this);
    if (d->collaborationCommitNotificationBarrier
        && !d->collaborationTransactionControlGranted) {
        if (d->collaborationAtomicPresentationAuditActive
            && d->collaborationAtomicPresentationAuditReadOnly) {
            d->collaborationAtomicPresentationAuditViolated = true;
        }
        throw Base::RuntimeError(
            "transaction, undo, and redo control is unavailable during a prepared commit");
    }
    if (d->collaborationReplayingNotifications.load(std::memory_order_acquire)) {
        // A slot running inside the replay (on the replaying owner thread, or in
        // a blocking notification marshalled to the GUI thread) must not control
        // transactions. Any other thread only raced the owner's replay: wait for
        // it to finish, servicing marshalled notifications on the GUI thread.
        const bool reentrant = isCollaborationOwnerThread()
            || MainThreadSignalConfig::insideBlockingInvoke();
        if (reentrant || !waitForNotificationReplay(d->collaborationReplayingNotifications)) {
            throw Base::RuntimeError(
                "transaction, undo, and redo control is unavailable while collaboration notifications replay");
        }
    }
}

int Document::nestedCommitTransactionId() const noexcept
{
    // A nested transaction that will be folded into a parked one is deleted
    // straight after the fold, so it must NOT reuse the parent's id:
    // _openTransaction() throws on an id already in mUndoMap, and the parent
    // is registered there.
    //
    // A nested transaction that has nothing to fold into *becomes* the
    // caller's, so it has to be born under the caller's booked id. Otherwise
    // activeUndoTransaction->getID() != bookedTransaction, and
    // Application::closeActiveTransaction(), which resolves documents by
    // getBookedTransactionID(), can never reach this document again.
    return (!d->nestedCommitParked || d->parkedNestedTransaction)
        ? 0
        : d->parkedNestedBookedTransaction;
}

int Document::openCollaborationCommitTransaction(
    std::string name,
    const bool retainUndoHistory)
{
    if (!d->collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError("collaboration commit notification barrier is not active");
    }
    Base::FlagToggler<bool> transactionGrant(d->collaborationTransactionControlGranted, false);
    if (retainUndoHistory) {
        Internal::PreparedLabelReferenceUpdates::preserveRedo(*this);
    }
    return _openTransaction(std::move(name), nestedCommitTransactionId(), true);
}

bool Document::commitCollaborationCommitTransaction(const bool retainUndoHistory)
{
    if (!d->collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError("collaboration commit notification barrier is not active");
    }
    Base::FlagToggler<bool> transactionGrant(d->collaborationTransactionControlGranted, false);
    return _commitTransaction(false, retainUndoHistory);
}

void Document::applyCollaborationRecomputeFailure(
    DocumentObject& object,
    const std::string_view diagnostic)
{
    if (!isCollaborationOwnerThread() || !d->collaborationCommitNotificationBarrier
        || !d->activeUndoTransaction || !d->suppressCollaborationRevisionPublication
        || object.getDocument() != this || !containsObject(&object)) {
        throw Base::RuntimeError(
            "detached recompute failure requires the coordinator commit boundary");
    }
    d->addRecomputeLog(
        diagnostic.empty() ? "detached feature recompute failed"
                           : std::string(diagnostic),
        &object);
    object.touch();
}

void Document::beginCollaborationCommitNotificationBarrier()
{
    // A second transaction inside the same notification barrier (rollback
    // stabilization) needs a new snapshot. Never reuse the consumed swaps.
    const bool renewing = d->collaborationCommitNotificationBarrier
        && d->collaborationBoundaryConsumed && !d->activeUndoTransaction;
    if (d->collaborationCommitNotificationBarrier && !renewing) {
        throw Base::RuntimeError("collaboration commit notification barrier is already active");
    }

    // The native transaction restores membership and properties, but its
    // generic object re-add path appends and activates restored objects.  Keep
    // the exact stable boundary state so rollback can restore identity, order,
    // and activation without allocating in the noexcept recovery path.
    auto boundaryObjectOrder = d->objectArray;
    auto boundaryPendingRemove = d->pendingRemove;
    auto boundaryObjectIdentities = d->collaborationObjectIdentities;
    std::vector<DocumentP::CollaborationBoundaryObjectSchedulerState>
        boundaryObjectSchedulerStates;
    boundaryObjectSchedulerStates.reserve(boundaryObjectOrder.size());
    for (auto* object : boundaryObjectOrder) {
        boundaryObjectSchedulerStates.push_back(
            {object,
             object->getStatus(),
             object->isTouched(),
             object->ExpressionEngine.getStatus(),
             object->touchedProps});
    }
    auto* boundaryActiveObject = d->activeObject;
    auto boundaryTouchedObjects = d->touchedObjs;
    decltype(d->collaborationBoundaryRecomputeLog) boundaryRecomputeLog;
    for (const auto& [object, error] : d->_RecomputeLog) {
        boundaryRecomputeLog.emplace(
            object,
            std::make_unique<DocumentObjectExecReturn>(error->Why, error->Which));
    }

    d->collaborationBoundaryObjectOrder = std::move(boundaryObjectOrder);
    d->collaborationBoundaryPendingRemove = std::move(boundaryPendingRemove);
    d->collaborationBoundaryObjectIdentities = std::move(boundaryObjectIdentities);
    d->collaborationBoundaryObjectSchedulerStates =
        std::move(boundaryObjectSchedulerStates);
    d->collaborationBoundaryTouchedObjects = std::move(boundaryTouchedObjects);
    d->collaborationBoundaryRecomputeLog = std::move(boundaryRecomputeLog);
    d->collaborationBoundaryActiveObject = boundaryActiveObject;
    d->collaborationBoundaryConsumed = false;
    d->collaborationBoundaryTransactionId = 0;
    if (renewing) {
        return; // Keep deferred notifications and publication suppression.
    }
    d->collaborationDeferredNotifications.clear();
    d->collaborationDeferredNotifications.reserve(64);
    d->collaborationDeferredExternalRecomputes.clear();
    d->collaborationDeferredExternalRecomputes.reserve(8);
    d->collaborationObservedStructuralEffects.clear();
    d->collaborationObservedStructuralEffects.reserve(16);
    d->collaborationImportNewObjects.clear();
    d->collaborationActiveImportReplay.reset();
    d->collaborationImportDeferralActive = false;
    d->collaborationSpreadsheetRecomputeSchemaObject = nullptr;
    d->collaborationPreparedUndoSlot.clear();
    d->collaborationPreparedUndoSlot.push_back(nullptr);
    d->collaborationHistoryChanged = false;
    d->collaborationUnrecordedDocumentChange = false;
    d->collaborationBoundaryStickyTokens = {
        d->fileChangeTokens.model.sticky,
        d->fileChangeTokens.appearance.sticky,
        d->fileChangeTokens.compatibility.sticky
    };
    d->documentGraphWritePending.fetch_add(1, std::memory_order_acq_rel);
    try {
        d->documentGraphMutex.lock();
    }
    catch (...) {
        d->documentGraphWritePending.fetch_sub(1, std::memory_order_release);
        throw;
    }
    d->documentGraphWriteOwner.store(std::this_thread::get_id(), std::memory_order_release);
    GetApplication().beginCollaborationTransactionSignalSuppression();
    d->collaborationCommitNotificationBarrier = true;
    d->collaborationLifecycleMutationBlockDepth.fetch_add(1, std::memory_order_release);
}

void Document::prepareCollaborationCommitFinalization()
{
    if (!d->collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError("collaboration commit notification barrier is not active");
    }
    d->collaborationDeferredNotifications.reserve(
        d->collaborationDeferredNotifications.size() + 4);
    if (d->collaborationPreparedUndoSlot.empty()) {
        d->collaborationPreparedUndoSlot.push_back(nullptr);
    }
    if (const auto hook = Internal::PreparedLabelReferenceUpdates::finalizationTestHook.load()) {
        hook(*this);
    }
    if (d->activeUndoTransaction && d->activeTransactionFileChanges) {
        // rollback discards this hidden slot; final commitment only consumes it.
        d->transactionFileChanges.insert_or_assign(d->activeUndoTransaction->getID(),
                                                   *d->activeTransactionFileChanges);
    }
    if (d->nestedCommitParked && d->parkedNestedTransaction && d->activeUndoTransaction) {
        d->activeUndoTransaction->prepareMergeInto(*d->parkedNestedTransaction);
    }
}

namespace
{
constexpr const char* DeferredExternalRecomputeFailure =
    "deferred external recompute propagation failed";

// Destroyed when the owner task finishes or is dropped. The source owner waits
// on this so a touch observer can run, and can call back into the source,
// before the source commit returns.
struct ExternalRecomputeCompletion
{
    std::shared_ptr<std::atomic<bool>> done;
    std::shared_ptr<DocumentExecutionLane> sourceLane;

    ~ExternalRecomputeCompletion() noexcept
    {
        if (done) {
            if (sourceLane) {
                // Publish under the source lane's wait mutex: a completion that
                // races the predicate-to-wait handoff is then either observed by
                // the predicate or wakes the registered waiter. This destructor
                // also runs when a queued dispatch task is dropped.
                sourceLane->publishExternalCompletion(*done);
            }
            else {
                done->store(true, std::memory_order_release);
            }
        }
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (const auto hook =
                App::Internal::externalRecomputeCompletionPublishedTestHook.load(
                    std::memory_order_acquire)) {
            try {
                hook();
            }
            catch (...) {
            }
        }
#endif
    }
};

bool deferredExternalIdentityMatches(const Document& document, const DocumentIdentity& expected)
{
    const auto identity = GetApplication().collaborationRegistry().identity(document);
    return identity && *identity == expected;
}

}  // namespace

namespace App
{
class DocumentGraphWriteGuard
{
public:
    explicit DocumentGraphWriteGuard(Document& document)
        : _document(&document)
    {
        auto& priv = *_document->d;
        if (priv.documentGraphWriteOwner.load(std::memory_order_acquire)
            == std::this_thread::get_id()) {
            ++priv.documentGraphWriteDepth;
            return;
        }
        priv.documentGraphWritePending.fetch_add(1, std::memory_order_acq_rel);
        try {
            priv.documentGraphMutex.lock();
        }
        catch (...) {
            priv.documentGraphWritePending.fetch_sub(1, std::memory_order_release);
            throw;
        }
        priv.documentGraphWriteOwner.store(std::this_thread::get_id(), std::memory_order_release);
        priv.documentGraphWriteDepth = 1;
        _outer = true;
    }

    ~DocumentGraphWriteGuard()
    {
        if (!_document) {
            return;
        }
        auto& priv = *_document->d;
        if (!_outer) {
            if (priv.documentGraphWriteDepth > 0) {
                --priv.documentGraphWriteDepth;
            }
            return;
        }
        priv.documentGraphWriteDepth = 0;
        priv.documentGraphWriteOwner.store(std::thread::id {}, std::memory_order_release);
        priv.documentGraphMutex.unlock();
        priv.documentGraphWritePending.fetch_sub(1, std::memory_order_release);
    }

    DocumentGraphWriteGuard(const DocumentGraphWriteGuard&) = delete;
    DocumentGraphWriteGuard& operator=(const DocumentGraphWriteGuard&) = delete;

private:
    Document* _document {nullptr};
    bool _outer {false};
};
}  // namespace App

void Document::poisonDeferredExternalRecomputeSource(
    const CollaborationDeferredExternalRecompute& record) noexcept
{
    try {
        if (!record.sourceDocument.instanceId) {
            return;
        }
        const auto lane = DocumentExecutionLane::find(record.sourceDocument.instanceId);
        if (!lane) {
            return;
        }
        lane->postExternalRecompute([record] {
            const DocumentCollaborationService::LifecyclePin pin(record.sourceLifetimeGate.lock());
            Document* source = pin.document();
            if (!source || !source->isCollaborationOwnerThread()) {
                return;
            }
            std::lock_guard commitLock(source->collaborationCommitMutex());
            DocumentGraphWriteGuard graphGuard(*source);
            if (!deferredExternalIdentityMatches(*source, record.sourceDocument)) {
                return;
            }
            source->poisonCollaborationCommit(DeferredExternalRecomputeFailure);
        });
    }
    catch (const DocumentWouldBlock&) {
        try {
            FC_ERR("Deferred external recompute source poison refused by closing lane");
        }
        catch (...) {
        }
    }
    catch (...) {
        try {
            FC_ERR("Failed to queue deferred external recompute source poison");
        }
        catch (...) {
        }
    }
}

void Document::executeDeferredExternalRecompute(const CollaborationDeferredExternalRecompute& record)
{
    // The pin covers the mutation only. It is released before the touch signal
    // so an observer on this owner thread can close the document; other threads
    // still cannot, because this dispatch is in progress. Construction is inside
    // the try so an allocation failure poisons the source instead of vanishing
    // into postExternalRecompute's discarded future.
    std::unique_ptr<DocumentCollaborationService::LifecyclePin> pin;
    Document* target = nullptr;
    bool stable = false;
    BOOST_SCOPE_EXIT_ALL(&) {
        if (stable && target) {
            target->finishCollaborationStableReadCapture();
            stable = false;
        }
    };
    try {
        pin = std::make_unique<DocumentCollaborationService::LifecyclePin>(
            record.lifetimeGate.lock());
        target = pin->document();
        if (!target || !target->isCollaborationOwnerThread()) {
            return;
        }
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (Internal::failNextDeferredExternalExecute.exchange(false)) {
            throw std::runtime_error("deferred external execute failure test");
        }
#endif
        DocumentObject* live = nullptr;
        {
            std::lock_guard commitLock(target->collaborationCommitMutex());
            DocumentGraphWriteGuard graphGuard(*target);
            if (!deferredExternalIdentityMatches(*target, record.document)) {
                return;
            }
            DocumentObject* object = target->getObjectByID(record.objectId);
            if (!object) {
                return;
            }
            {
                std::lock_guard backlinks(Internal::recomputeBacklinkMutex());
                const auto token = record.object.lock();
                if (!token || object->_recomputeBacklinkTarget != token
                    || token->objectId != record.objectId
                    || token->attachmentId != record.attachmentId
                    || token->documentInstanceId != record.document.instanceId) {
                    return;
                }
            }

            CollaborationExternalTouchLease lease([record] {
                try {
                    const auto lane = DocumentExecutionLane::find(record.document.instanceId);
                    if (!lane) {
                        return;
                    }
                    lane->postExternalRecompute([record] {
                        Document::executeDeferredExternalRecompute(record);
                    });
                }
                catch (const DocumentWouldBlock&) {
                    FC_ERR("Deferred external recompute retry refused by target lane");
                    Document::poisonDeferredExternalRecomputeSource(record);
                }
                catch (...) {
                    Document::poisonDeferredExternalRecomputeSource(record);
                }
            });
            if (!lease.acquired()) {
                return;
            }

            try {
                object->enforceRecomputeWithoutSignal(record.propertyNames);
                target->beginCollaborationStableReadCapture();
                stable = true;
                live = object;
            }
            catch (...) {
                target->poisonCollaborationCommit(DeferredExternalRecomputeFailure);
                Document::poisonDeferredExternalRecomputeSource(record);
                return;
            }
        }
        if (stable) {
            target->finishCollaborationStableReadCapture();
            stable = false;
        }
        // Drop the pin before observers run so this owner thread can close the
        // document. A foreign close is refused while the dispatch is still
        // active and no lifetime pin remains; a dispatch that still holds a
        // pin is drained by close before the document is deleted.
        pin.reset();
        if (!live) {
            return;
        }
        try {
            if (deferredExternalIdentityMatches(*target, record.document)) {
                target->emitCollaborationTouchedObject(*live);
            }
        }
        catch (...) {
            try {
                const auto identity = GetApplication().collaborationRegistry().identity(
                    record.document.instanceId);
                if (identity && *identity == record.document) {
                    target->poisonCollaborationCommit(DeferredExternalRecomputeFailure);
                }
            }
            catch (...) {
            }
            Document::poisonDeferredExternalRecomputeSource(record);
        }
        // The signal may have closed the document. Do not touch it again.
        target = nullptr;
        live = nullptr;
    }
    catch (...) {
        if (target) {
            try {
                std::lock_guard commitLock(target->collaborationCommitMutex());
                DocumentGraphWriteGuard graphGuard(*target);
                if (deferredExternalIdentityMatches(*target, record.document)) {
                    target->poisonCollaborationCommit(DeferredExternalRecomputeFailure);
                }
            }
            catch (...) {
            }
        }
        Document::poisonDeferredExternalRecomputeSource(record);
    }
}

void Document::enqueueDeferredExternalRecompute(
    const CollaborationDeferredExternalRecompute& record) noexcept
{
    try {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (const int failure = Internal::failNextDeferredExternalEnqueue.exchange(0)) {
            if (failure == 1) {
                throw std::runtime_error("deferred external enqueue failure test");
            }
            if (failure == 3) {
                throw DocumentWouldBlock("deferred external enqueue admission refused");
            }
            throw 42;
        }
#endif
        const auto live =
            GetApplication().collaborationRegistry().identity(record.document.instanceId);
        if (!live || *live != record.document) {
            return;
        }
        const auto lane = DocumentExecutionLane::find(record.document.instanceId);
        if (!lane) {
            return;
        }
        // Already on the foreign owner: run here. Waiting for our own queue
        // would deadlock.
        if (lane->isOwnerThread()) {
            executeDeferredExternalRecompute(record);
            return;
        }

        auto done = std::make_shared<std::atomic<bool>>(false);
        auto completion = std::make_shared<ExternalRecomputeCompletion>();
        completion->done = done;
        std::shared_ptr<DocumentExecutionLane> sourceLane;
        if (isCollaborationOwnerThread()) {
            sourceLane = DocumentExecutionLane::find(record.sourceDocument.instanceId);
            completion->sourceLane = sourceLane;
        }
        // The task owns the only completion handle, so dropping the task
        // (irrevocable close) wakes a waiter instead of leaving it blocked.
        auto [future, task] = DocumentExecutionLane::makeDispatchTask(
            [record, completion = std::move(completion)] {
                static_cast<void>(completion);
                Document::executeDeferredExternalRecompute(record);
            });
        static_cast<void>(future);

        bool waitForCompletion = false;
        {
            std::lock_guard lock(lane->_mutex);
            if (lane->_shutdownRequested || !lane->_ownerDocumentAlive || lane->_closeIrrevocable) {
                return;
            }
            // Only an idle owner is waited on. A busy owner (open command, or a
            // dispatch that may be waiting for us) keeps the touch queued.
            waitForCompletion = static_cast<bool>(sourceLane) && !lane->_active
                && lane->_activeDispatchCount == 0 && !lane->_applicationClosing
                && lane->_dispatchQueue.empty();
            lane->_dispatchQueue.push_back(std::move(task));
            lane->_workAvailable.notify_one();
        }
        if (waitForCompletion) {
            sourceLane->drainDispatchQueueUntil(*done);
        }
    }
    catch (const DocumentWouldBlock&) {
        FC_ERR("Deferred external recompute admission refused by target lane");
        poisonDeferredExternalRecomputeSource(record);
    }
    catch (const std::exception& exception) {
        FC_ERR("Failed to queue deferred external recompute: " << exception.what());
        try {
            if (deferredExternalIdentityMatches(*this, record.sourceDocument)) {
                std::lock_guard commitLock(collaborationCommitMutex());
                DocumentGraphWriteGuard graphGuard(*this);
                if (deferredExternalIdentityMatches(*this, record.sourceDocument)) {
                    poisonCollaborationCommit(DeferredExternalRecomputeFailure);
                    return;
                }
            }
        }
        catch (...) {
        }
        poisonDeferredExternalRecomputeSource(record);
    }
    catch (...) {
        FC_ERR("Failed to queue deferred external recompute");
        poisonDeferredExternalRecomputeSource(record);
    }
}

void Document::finishCollaborationCommitNotificationBarrier(bool committed) noexcept
{
    const bool deferStableNotification =
        d->collaborationRecomputeStableNotificationDeferred;
    if (!d->collaborationCommitNotificationBarrier) {
        return;
    }

    // A read-only boundary keeps its branch; sticky properties and scheduler
    // changes count even when the native transaction has no property records.
    // A failed operation keeps redo only after a complete rollback; document
    // metadata and sticky dirty state are outside the native transaction.
    // Successful edits retire the branch only after model commitment.
    std::list<Transaction*> retiredRedos;
    if (d->collaborationRedoHistoryParked) {
        if ((committed && d->collaborationHistoryChanged)
            || Internal::PreparedLabelReferenceUpdates::hasUnrestoredChanges(*this)) {
            Internal::PreparedLabelReferenceUpdates::clearRedos(*this, &retiredRedos);
            retiredRedos.splice(retiredRedos.end(), d->collaborationParkedRedos);
            d->collaborationParkedRedoMap.clear();
        }
        else {
            std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
            mRedoTransactions.swap(d->collaborationParkedRedos);
            mRedoMap.swap(d->collaborationParkedRedoMap);
        }
        d->collaborationRedoHistoryParked = false;
    }
    const auto deleteRetiredRedos = [this](std::list<Transaction*>* retired) noexcept {
        for (auto* transaction : *retired) {
            discardTransactionFileState(transaction->getID());
            delete transaction;
        }
    };
    // A deleter stored inline cannot allocate after durable commitment.
    std::unique_ptr<std::list<Transaction*>, decltype(deleteRetiredRedos)> retiringRedoGuard(
        &retiredRedos, deleteRetiredRedos);

    // The preallocated finalization slot also owns a non-history transaction
    // retired by recompute. Its removed objects must survive the entire replay:
    // deletion observers still hold Selection and view-provider pointers to them.
    std::unique_ptr<Transaction> retiringTransaction(
        d->collaborationPreparedUndoSlot.empty()
            ? nullptr : d->collaborationPreparedUndoSlot.front());
    auto notifications = std::move(d->collaborationDeferredNotifications);
    auto externalRecomputes = std::move(d->collaborationDeferredExternalRecomputes);
    d->collaborationDeferredNotifications.clear();
    d->collaborationDeferredExternalRecomputes.clear();
    d->collaborationObservedStructuralEffects.clear();
    d->collaborationImportNewObjects.clear();
    d->collaborationActiveImportReplay.reset();
    d->collaborationPreparedUndoSlot.clear();
    d->collaborationTransactionControlGranted = false;
    d->collaborationCompatibilityStructuralMutationGranted = false;
    d->collaborationDerivedRecomputeGranted = false;
    d->collaborationDeferredRecomputeBlocked = false;
    d->collaborationImportDeferralActive = false;
    d->collaborationSpreadsheetRecomputeSchemaObject = nullptr;
    d->collaborationCommitNotificationBarrier = false;
    d->documentGraphWriteOwner.store(std::thread::id {}, std::memory_order_release);
    d->documentGraphMutex.unlock();
    d->documentGraphWritePending.fetch_sub(1, std::memory_order_release);
    d->collaborationBoundaryObjectOrder.clear();
    d->collaborationBoundaryPendingRemove.clear();
    d->collaborationBoundaryObjectIdentities.clear();
    d->collaborationBoundaryObjectSchedulerStates.clear();
    d->collaborationBoundaryTouchedObjects.clear();
    d->collaborationBoundaryRecomputeLog.clear();
    d->collaborationBoundaryActiveObject = nullptr;
    d->collaborationBoundaryConsumed = false;
    d->collaborationBoundaryTransactionId = 0;
    try {
        GetApplication().endCollaborationTransactionSignalSuppression();
    }
    catch (const std::exception& exception) {
        FC_ERR("Failed to end collaboration transaction signal suppression: "
               << exception.what());
    }
    catch (...) {
        FC_ERR("Failed to end collaboration transaction signal suppression");
    }

    const auto emitBecameStable = [this, deferStableNotification]() noexcept {
        if (deferStableNotification) {
            return;
        }
        if (d->pendingRemovalProcessing.load(std::memory_order_acquire)
            || !d->pendingRemove.empty()) {
            return;
        }
        try {
            emitCollaborationBecameStable();
        }
        catch (const std::exception& exception) {
            FC_ERR("Deferred collaboration stable notification failed: "
                   << exception.what());
        }
        catch (...) {
            FC_ERR("Deferred collaboration stable notification failed with unknown exception");
        }
    };

    if (!committed) {
        retiringTransaction.reset();
        d->collaborationLifecycleMutationBlockDepth.fetch_sub(1, std::memory_order_release);
        emitBecameStable();
        return;
    }

    // Touch foreign dependents before observer replay. An idle owner runs the
    // touch before this returns, so an observer can close that document during
    // publication. A busy owner keeps the touch queued.
    for (const auto& record : externalRecomputes) {
        enqueueDeferredExternalRecompute(record);
    }

    d->collaborationReplayingNotifications.store(true, std::memory_order_release);

    bool globalBeforeCloseEmitted = false;
    const auto reportNotificationFailure = [](const char* stage, const std::exception* exception) {
        if (exception) {
            FC_WARN("Deferred collaboration " << stage << " notification failed: "
                                              << exception->what());
        }
        else {
            FC_WARN("Deferred collaboration " << stage
                                              << " notification failed with unknown exception");
        }
    };
    // Deletion replay is irrevocable: a failing extension must not skip
    // Selection, view-provider teardown, or later deletion observers. Keep
    // ordinary signal delivery unchanged and marshal the entire resilient
    // delivery synchronously before releasing retirement ownership.
    struct ScopedDeletedName
    {
        DocumentObject& object;
        const std::string* previousName {nullptr};
        const std::string* previousBacklinkName {nullptr};

        ScopedDeletedName(DocumentObject& obj, const std::string& name)
            : object(obj)
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            previousName = object.pcNameInDocument;
            previousBacklinkName = object._recomputeBacklinkTarget->nameInDocument;
            if (!previousName && !name.empty()) {
                object.pcNameInDocument = &name;
                object._recomputeBacklinkTarget->nameInDocument = &name;
            }
        }

        ~ScopedDeletedName()
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            object.pcNameInDocument = previousName;
            object._recomputeBacklinkTarget->nameInDocument = previousBacklinkName;
        }
    };
    const auto emitDeletion = [&](const CollaborationDeferredNotification& notification,
                                  auto& signal, auto&&... args) {
        auto& object = *notification.object;
        // Keep the retired object's name available through the synchronous
        // signal, including when a receiver runs on the main thread.
        ScopedDeletedName deletedName(object, notification.text);
        auto deliver = [&] {
            signal.underlying().emit_resilient(
                [&](std::exception_ptr failure) {
                    try {
                        std::rethrow_exception(failure);
                    }
                    catch (const std::exception& exception) {
                        reportNotificationFailure("deletion observer", &exception);
                    }
                    catch (...) {
                        reportNotificationFailure("deletion observer", nullptr);
                    }
                },
                object, args...);
        };
        if (MainThreadSignalConfig::isMainThread()) {
            deliver();
        }
        else {
            std::optional<Base::PyGILStateRelease> release;
            if (Py_IsInitialized() && PyGILState_Check()) {
                release.emplace();
            }
            MainThreadSignalConfig::invoke(std::move(deliver), /*blocking=*/true);
        }
    };
    const auto emit = [&](const CollaborationDeferredNotification& notification) {
        // An object can leave the document inside the barrier: a Draft link
        // array rebuilds its elements from execute(), which the coordinator
        // now runs here rather than in a detached process. Its queued change
        // notifications then describe an object that has since been detached,
        // and replaying one reaches through a pointer whose signals are gone.
        // Only the change notifications are dropped -- creation, deletion and
        // document-scoped records still describe real transitions, and the
        // object's own deletion notification already reports its departure.
        switch (notification.kind) {
            case CollaborationDeferredNotificationKind::ObjectBeforeChange:
            case CollaborationDeferredNotificationKind::ObjectEarlyChanged:
            case CollaborationDeferredNotificationKind::ObjectChanged:
            case CollaborationDeferredNotificationKind::TouchedObject:
            case CollaborationDeferredNotificationKind::RelabelObject:
            case CollaborationDeferredNotificationKind::RecomputedObject:
                // The object may already be destroyed, so this cannot ask it
                // anything -- isAttachedToDocument() is virtual and reading a
                // freed vtable is how this crashed in the first place. Compare
                // the pointer against the document's own list instead: an
                // object that is still a member of the document is in it, and
                // nothing else is dereferenced.
                if (!notification.object
                    || std::ranges::find(d->objectArray, notification.object)
                        == d->objectArray.end()) {
                    return;
                }
                break;
            case CollaborationDeferredNotificationKind::PropertyChanged:
            case CollaborationDeferredNotificationKind::ChangePropertyEditor:
            case CollaborationDeferredNotificationKind::AppendDynamicProperty:
            case CollaborationDeferredNotificationKind::RenameDynamicProperty: {
                // Same reasoning for a property: its owner may be gone, and the
                // property died with it. RemoveDynamicProperty is deliberately
                // excluded -- it retains the property it announces, so it stays
                // valid even once its container has left.
                const auto* owner = notification.propertyContainer;
                if (!owner) {
                    break;
                }
                if (owner == static_cast<const PropertyContainer*>(this)) {
                    break;
                }
                const bool ownerIsLive = std::ranges::any_of(
                    d->objectArray, [owner](const DocumentObject* candidate) {
                        return static_cast<const PropertyContainer*>(candidate) == owner;
                    });
                if (!ownerIsLive) {
                    return;
                }
                break;
            }
            default:
                break;
        }
        switch (notification.kind) {
            case CollaborationDeferredNotificationKind::DocumentBeforeChange:
                signalBeforeChange(*this, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::DocumentChanged:
                signalChanged(*this, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::FileChangeStateChanged:
                signalFileChangeStateChanged()(*this);
                break;
            case CollaborationDeferredNotificationKind::ObjectBeforeChange:
                signalBeforeChangeObject(*notification.object, *notification.property);
                notification.object->signalBeforeChange(
                    *notification.object, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::ObjectEarlyChanged:
                notification.object->signalEarlyChanged(
                    *notification.object, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::ObjectChanged:
                signalChangedObject(*notification.object, *notification.property);
                notification.object->signalChanged(*notification.object, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::PropertyChanged:
                notification.property->signalChanged(*notification.property);
                break;
            case CollaborationDeferredNotificationKind::TouchedObject:
                signalTouchedObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::RelabelObject:
                signalRelabelObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::BeforeRecompute:
                signalBeforeRecompute(*this);
                break;
            case CollaborationDeferredNotificationKind::RecomputedObject:
                signalRecomputedObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::Recomputed: {
                // The recomputed set is captured before the commit settles, so
                // a feature that removed objects during its execute() -- a
                // Draft link array rebuilding its elements -- leaves freed
                // pointers in it. Hand observers only what the document still
                // holds.
                std::vector<DocumentObject*> live;
                live.reserve(notification.objects.size());
                std::ranges::copy_if(
                    notification.objects,
                    std::back_inserter(live),
                    [this](DocumentObject* candidate) {
                        return candidate
                            && std::ranges::find(d->objectArray, candidate)
                                != d->objectArray.end();
                    });
                signalRecomputed(*this, live);
                break;
            }
            case CollaborationDeferredNotificationKind::OpenTransaction:
                if (!deferStableNotification) {
                    signalOpenTransaction(*this, notification.text);
                }
                break;
            case CollaborationDeferredNotificationKind::CommitTransaction:
                if (deferStableNotification) {
                    break;
                }
                if (!globalBeforeCloseEmitted) {
                    globalBeforeCloseEmitted = true;
                    GetApplication().signalBeforeCloseTransaction(false);
                }
                signalCommitTransaction(*this);
                break;
            case CollaborationDeferredNotificationKind::Undo:
                signalUndo(*this);
                break;
            case CollaborationDeferredNotificationKind::Redo:
                signalRedo(*this);
                break;
            case CollaborationDeferredNotificationKind::AbortTransaction:
                signalAbortTransaction(*this);
                break;
            case CollaborationDeferredNotificationKind::BecameStable:
                // Coalesce every intermediate recompute/transaction stable
                // marker.  The authoritative notification is emitted once,
                // after replay and all collaboration boundary state unwind.
                break;
            case CollaborationDeferredNotificationKind::NewObject:
                signalNewObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::DeletedObject:
                emitDeletion(notification, signalDeletedObject);
                break;
            case CollaborationDeferredNotificationKind::TransactionAppendObject:
                signalTransactionAppend(*notification.object, notification.transaction);
                break;
            case CollaborationDeferredNotificationKind::TransactionRemoveObject:
                emitDeletion(notification, signalTransactionRemove, notification.transaction);
                break;
            case CollaborationDeferredNotificationKind::ActivatedObject:
                signalActivatedObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::AppendDynamicProperty:
                GetApplication().signalAppendDynamicProperty(*notification.property);
                break;
            case CollaborationDeferredNotificationKind::RemoveDynamicProperty:
                GetApplication().signalRemoveDynamicProperty(*notification.property);
                break;
            case CollaborationDeferredNotificationKind::RenameDynamicProperty:
                GetApplication().signalRenameDynamicProperty(
                    *notification.property, notification.text.c_str());
                break;
            case CollaborationDeferredNotificationKind::ChangePropertyEditor:
                signalChangePropertyEditor(*this, *notification.property);
                break;
            case CollaborationDeferredNotificationKind::BeforeAddingDynamicExtension: {
                const auto* container = dynamic_cast<const ExtensionContainer*>(
                    notification.propertyContainer);
                if (!container) {
                    throw std::logic_error(
                        "deferred dynamic-extension notification lost its container");
                }
                GetApplication().signalBeforeAddingDynamicExtension(
                    *container, notification.text);
                break;
            }
            case CollaborationDeferredNotificationKind::AddedDynamicExtension: {
                const auto* container = dynamic_cast<const ExtensionContainer*>(
                    notification.propertyContainer);
                if (!container) {
                    throw std::logic_error(
                        "deferred dynamic-extension notification lost its container");
                }
                GetApplication().signalAddedDynamicExtension(
                    *container, notification.text);
                break;
            }
            case CollaborationDeferredNotificationKind::ImportObjects: {
                const auto setImporting = [&](bool importing) {
                    for (auto* object : notification.objects) {
                        if (object && object->isAttachedToDocument()
                            && object->getDocument() == this && containsObject(object)) {
                            object->setStatus(ObjImporting, importing);
                        }
                    }
                };
                setImporting(true);
                try {
                    signalImportObjects(
                        notification.objects, notification.importReplay->reader());
                }
                catch (...) {
                    try {
                        notification.importReplay->restoreImportedFiles(
                            notification.objects);
                    }
                    catch (...) {
                    }
                    throw;
                }
                notification.importReplay->restoreImportedFiles(notification.objects);
                break;
            }
            case CollaborationDeferredNotificationKind::FinishRestoreObject:
                signalFinishRestoreObject(*notification.object);
                break;
            case CollaborationDeferredNotificationKind::FinishImportObjects: {
                const auto clearImporting = [&] {
                    for (auto* object : notification.objects) {
                        if (object && object->isAttachedToDocument()
                            && object->getDocument() == this && containsObject(object)) {
                            object->setStatus(ObjImporting, false);
                        }
                    }
                };
                try {
                    signalFinishImportObjects(notification.objects);
                }
                catch (...) {
                    clearImporting();
                    throw;
                }
                clearImporting();
                break;
            }
        }
    };

    for (const auto& notification : notifications) {
        try {
            emit(notification);
        }
        catch (const std::exception& exception) {
            reportNotificationFailure("observer", &exception);
        }
        catch (...) {
            reportNotificationFailure("observer", nullptr);
        }
        if (notification.kind == CollaborationDeferredNotificationKind::CommitTransaction
            && globalBeforeCloseEmitted) {
            try {
                GetApplication().signalCloseTransaction(false);
            }
            catch (const std::exception& exception) {
                reportNotificationFailure("transaction-close", &exception);
            }
            catch (...) {
                reportNotificationFailure("transaction-close", nullptr);
            }
            globalBeforeCloseEmitted = false;
        }
    }
    // Defensive fallback if a future replay path separates the paired global
    // close from its document commit notification.
    if (globalBeforeCloseEmitted) {
        try {
            GetApplication().signalCloseTransaction(false);
        }
        catch (const std::exception& exception) {
            reportNotificationFailure("transaction-close", &exception);
        }
        catch (...) {
            reportNotificationFailure("transaction-close", nullptr);
        }
    }
    // Destroy the retiring objects only after every deletion observer has run,
    // and before the stable notification can allow the document to be closed.
    retiringTransaction.reset();
    d->collaborationReplayingNotifications.store(false, std::memory_order_release);
    Transaction* evictedUndo = nullptr;
    int evictedUndoId = 0;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        if (mUndoTransactions.size() > d->UndoMaxStackSize) {
            evictedUndo = mUndoTransactions.front();
            evictedUndoId = evictedUndo->getID();
            mUndoMap.erase(evictedUndoId);
            mUndoTransactions.pop_front();
        }
    }
    if (evictedUndo) {
        discardTransactionFileState(evictedUndoId);
        delete evictedUndo;
    }
    d->collaborationLifecycleMutationBlockDepth.fetch_sub(1, std::memory_order_release);
    emitBecameStable();
}

void Document::emitCollaborationObjectBeforeChange(DocumentObject& object,
                                                   const Property& property)
{
    if (d->collaborationCommitNotificationBarrier) {
        return;  // onBeforeChangeProperty queued the combined document/object boundary.
    }
    object.signalBeforeChange(object, property);
}

void Document::emitCollaborationObjectEarlyChanged(DocumentObject& object,
                                                   const Property& property)
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::ObjectEarlyChanged,
             &object,
             const_cast<Property*>(&property)});
        return;
    }
    object.signalEarlyChanged(object, property);
}

void Document::emitCollaborationObjectChanged(DocumentObject& object, const Property& property)
{
    if (d->collaborationCommitNotificationBarrier) {
        return;  // onChangedProperty queued the combined document/object boundary.
    }
    object.signalChanged(object, property);
}

void Document::emitCollaborationPropertyChanged(Property& property)
{
    if (saveBookkeepingPropertySuppressed(*d, &property)) {
        return;
    }
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::PropertyChanged,
            dynamic_cast<DocumentObject*>(property.getContainer()),
            &property};
        notification.propertyContainer = property.getContainer();
        d->collaborationDeferredNotifications.push_back(std::move(notification));
        return;
    }
    property.signalChanged(property);
}

void Document::emitCollaborationTouchedObject(DocumentObject& object)
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::TouchedObject, &object});
        return;
    }
    signalTouchedObject(object);
}

void Document::emitCollaborationRelabelObject(DocumentObject& object)
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::RelabelObject, &object});
        return;
    }
    signalRelabelObject(object);
}

void Document::emitCollaborationNewObject(DocumentObject& object)
{
    markFileChange(DocumentFileChange::Model);
    if (d->collaborationCommitNotificationBarrier) {
        const auto firstObjectNotification = std::ranges::find_if(
            d->collaborationDeferredNotifications,
            [&object](const CollaborationDeferredNotification& notification) {
                return notification.object == &object
                    || notification.propertyContainer == &object;
            });
        d->collaborationDeferredNotifications.insert(
            firstObjectNotification,
            {CollaborationDeferredNotificationKind::NewObject, &object});
        return;
    }
    signalNewObject(object);
}

void Document::emitCollaborationDeletedObject(DocumentObject& object)
{
    markFileChange(DocumentFileChange::Model);
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::DeletedObject, &object};
        if (object.getNameInDocument()) {
            notification.text = object.getNameInDocument();
        }
        d->collaborationDeferredNotifications.push_back(std::move(notification));
        return;
    }
    signalDeletedObject(object);
}

void Document::emitCollaborationTransactionAppendObject(DocumentObject& object,
                                                        Transaction* transaction)
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::TransactionAppendObject, &object});
        d->collaborationDeferredNotifications.back().transaction = transaction;
        return;
    }
    signalTransactionAppend(object, transaction);
}

void Document::emitCollaborationTransactionRemoveObject(DocumentObject& object,
                                                        Transaction* transaction)
{
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::TransactionRemoveObject, &object};
        notification.transaction = transaction;
        if (object.getNameInDocument()) {
            notification.text = object.getNameInDocument();
        }
        d->collaborationDeferredNotifications.push_back(std::move(notification));
        return;
    }
    signalTransactionRemove(object, transaction);
}

void Document::emitCollaborationActivatedObject(DocumentObject& object)
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::ActivatedObject, &object});
        return;
    }
    signalActivatedObject(object);
}

void Document::emitCollaborationAppendDynamicProperty(Property& property)
{
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::AppendDynamicProperty,
            dynamic_cast<DocumentObject*>(property.getContainer()),
            &property};
        // The property can be destroyed when a just-created object is removed
        // before publication.  Retain the owning object identity so transient
        // notification coalescing removes this entry without touching the
        // property pointer.
        notification.propertyContainer = property.getContainer();
        d->collaborationDeferredNotifications.push_back(std::move(notification));
        return;
    }
    GetApplication().signalAppendDynamicProperty(property);
}

void Document::emitCollaborationChangePropertyEditor(const Property& property)
{
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::ChangePropertyEditor,
            dynamic_cast<DocumentObject*>(property.getContainer()),
            const_cast<Property*>(&property)};
        notification.propertyContainer = property.getContainer();
        d->collaborationDeferredNotifications.push_back(std::move(notification));
        return;
    }
    signalChangePropertyEditor(*this, property);
}

bool Document::discardCollaborationTransientObjectNotifications(
    const DocumentObject* object, const PropertyContainer* container)
{
    const bool wasAdded = std::ranges::any_of(
        d->collaborationDeferredNotifications,
        [object](const CollaborationDeferredNotification& notification) {
            return notification.kind == CollaborationDeferredNotificationKind::NewObject
                && notification.object == object;
        });
    if (!wasAdded) {
        return false;
    }

    auto& notifications = d->collaborationDeferredNotifications;
    for (auto& notification : notifications) {
        auto& objects = notification.objects;
        objects.erase(std::remove(objects.begin(), objects.end(), object), objects.end());
    }
    notifications.erase(
        std::remove_if(
            notifications.begin(),
            notifications.end(),
            [object, container](const CollaborationDeferredNotification& notification) {
                if (notification.object == object) {
                    return true;
                }
                return notification.propertyContainer == container;
            }),
        notifications.end());
    return true;
}

bool Document::collaborationPreparationSupported() const
{
    auto containsMutablePythonPayload = [](const PropertyContainer& container) {
        std::vector<Property*> properties;
        container.getPropertyList(properties);
        return std::ranges::any_of(properties, [](const Property* property) {
            return property->isDerivedFrom<PropertyPythonObject>();
        });
    };

    if (containsMutablePythonPayload(*this)) {
        return false;
    }
    return std::ranges::none_of(d->objectArray, [&](const DocumentObject* object) {
        return containsMutablePythonPayload(*object);
    });
}

bool Document::dynamicPropertySchemaAffectsPersistence(const Property* property) noexcept
{
    return property && property->testStatus(Property::PropDynamic)
        && !property->testStatus(Property::PropNoPersist);
}

Property* Document::addDynamicProperty(std::string_view type,
                                       const char* name,
                                       const char* group,
                                       const char* doc,
                                       short attr,
                                       bool ro,
                                       bool hidden)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Restricted,
        "Document::addDynamicProperty");
    auto* property = PropertyContainer::addDynamicProperty(type, name, group, doc, attr, ro, hidden);
    if (dynamicPropertySchemaAffectsPersistence(property)) {
        // Document properties are not TransactionalObject payloads, so an
        // unrelated open object transaction cannot own or roll back this
        // schema change.
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    return property;
}

bool Document::changeDynamicProperty(const Property* property,
                                     const char* group,
                                     const char* doc)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Restricted,
        "Document::changeDynamicProperty");
    const std::string oldGroup = property && getPropertyGroup(property)
        ? getPropertyGroup(property)
        : "";
    const std::string oldDocumentation = property && getPropertyDocumentation(property)
        ? getPropertyDocumentation(property)
        : "";
    const bool changed = PropertyContainer::changeDynamicProperty(property, group, doc);
    const bool metadataChanged = property
        && (oldGroup != (getPropertyGroup(property) ? getPropertyGroup(property) : "")
            || oldDocumentation
                != (getPropertyDocumentation(property) ? getPropertyDocumentation(property) : ""));
    if (changed && metadataChanged && dynamicPropertySchemaAffectsPersistence(property)) {
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    return changed;
}

bool Document::renameDynamicProperty(Property* property, const char* name)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Restricted,
        "Document::renameDynamicProperty");
    const bool renamed = PropertyContainer::renameDynamicProperty(property, name);
    if (renamed && dynamicPropertySchemaAffectsPersistence(property)) {
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    return renamed;
}

bool Document::removeDynamicProperty(const char* name)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Restricted,
        "Document::removeDynamicProperty");
    auto* property = getDynamicPropertyByName(name);
    const bool track = dynamicPropertySchemaAffectsPersistence(property);
    const bool removed = PropertyContainer::removeDynamicProperty(name);
    if (removed && track) {
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    return removed;
}

void Document::setStatus(const Status pos, const bool on) // NOLINT
{
    if (d->StatusBits.test(static_cast<size_t>(pos)) == on) {
        return;
    }
    enforceAtomicPresentationMutationTarget(*this);
    if (pos == TempDoc) {
        auto& state = *d->fileNameState;
        std::lock_guard lock(state.mutex);
        d->StatusBits.set(static_cast<size_t>(pos), on);
        state.useTransientDir = on;
    }
    else {
        d->StatusBits.set(static_cast<size_t>(pos), on);
    }
}

// bool _has_cycle_dfs(const DependencyList & g, vertex_t u, default_color_type * color)
//{
//   color[u] = gray_color;
//   graph_traits < DependencyList >::adjacency_iterator vi, vi_end;
//   for (tie(vi, vi_end) = adjacent_vertices(u, g); vi != vi_end; ++vi)
//     if (color[*vi] == white_color)
//       if (has_cycle_dfs(g, *vi, color))
//         return true;            // cycle detected, return immediately
//       else if (color[*vi] == gray_color)        // *vi is an ancestor!
//         return true;
//   color[u] = black_color;
//   return false;
// }

bool Document::checkOnCycle()
{
    return false;
}

namespace
{
thread_local std::vector<Document*> replayParticipants;
thread_local bool historyReplayActive = false;
// Hold admission through the complete replay, including dependency rebuilding
// in signalUndoDocument. Refuse before replay can remove backlinks, invoke
// callbacks, create an inverse transaction, or consume a history entry.
template<typename LifecyclePin>
class ExternalSourceAdmission
{
public:
    ExternalSourceAdmission(Document& source,
                            const std::function<std::recursive_mutex&(Document&)>& commitMutex,
                            const std::function<bool(const Document&)>& mutationBoundary,
                            bool replay = false)
    {
        for (auto* dependent : externalSourceDependentDocuments(source, replay)) {
            if (replay && std::ranges::find(replayParticipants, dependent) != replayParticipants.end()) {
                continue; // The group already owns its pin, lock and barrier.
            }
            pins.push_back(std::make_unique<LifecyclePin>(
                dependent->collaborationService()));
            locks.emplace_back(commitMutex(*dependent), std::try_to_lock);
            if (!*pins.back() || !locks.back().owns_lock()
                || dependent->collaborationIdentity().state != DocumentLifecycleState::Live
                || dependent->testStatus(Document::Recomputing)
                || dependent->testStatus(Document::Restoring)
                || dependent->recomputeCoordinator().hasPendingWork()
                || mutationBoundary(*dependent)
                || dependent->collaborationNotificationsReplaying()) {
                throw Base::RuntimeError(
                    "cannot remove external source: dependent document '"
                    + std::string(dependent->getName())
                    + "' is recomputing or has an active collaboration boundary; retry after it ends");
            }
        }
    }

private:
    std::vector<std::unique_ptr<LifecyclePin>> pins;
    std::vector<std::unique_lock<std::recursive_mutex>> locks;
};
}

bool Document::undo(const int id)
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this, id] { return undo(id); });
    }
    return collaborationService().undoCompatibilityTransaction(id);
}

bool Document::undoCompatibilityTransactionImpl(const int id)
{
    // Replay must not throw across Qt.
    ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(*this);
    ExternalSourceAdmission<DocumentCollaborationService::LifecyclePin> dependentAdmission(
        *this,
        [](Document& dependent) -> std::recursive_mutex& {
            return dependent.collaborationCommitMutex();
        },
        [](const Document& dependent) {
            return dependent.collaborationLifecycleMutationBlocked()
                || dependent.d->collaborationCommitNotificationBarrier;
        }, true);

    if (id != 0) {
        const auto it = mUndoMap.find(id);
        if (it == mUndoMap.end()) {
            return false;
        }
        if (it->second != d->activeUndoTransaction) {
            while (!mUndoTransactions.empty() && mUndoTransactions.back() != it->second) {
                if (!undoCompatibilityTransactionImpl(0)) {
                    return false;
                }
            }
        }
    }

    if (d->activeUndoTransaction) {
        _commitTransaction(true);
    }
    if (mUndoTransactions.empty()) {
        return false;
    }
    // redo
    Transaction* currentUndo = mUndoTransactions.back();
    auto* pendingRedo = new Transaction(currentUndo->getID());
    pendingRedo->Name = currentUndo->Name;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        d->activeUndoTransaction = pendingRedo;
    }

    {
        Base::FlagToggler<bool> flag(d->undoing);
        // applying the undo
        currentUndo->apply(*this, false);

        // save the redo and unlink the applied undo before deleting it
        Transaction* retiredUndo = nullptr;
        {
            std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
            mRedoMap[d->activeUndoTransaction->getID()] = d->activeUndoTransaction;
            mRedoTransactions.push_back(d->activeUndoTransaction);
            d->activeUndoTransaction = nullptr;
            d->bookedTransaction = 0;

            retiredUndo = mUndoTransactions.back();
            mUndoMap.erase(retiredUndo->getID());
            mUndoTransactions.pop_back();
        }
        delete retiredUndo;
    }

    for (const auto& obj : d->objectArray) {
        if (obj->testStatus(ObjectStatus::PendingTransactionUpdate)) {
            obj->onUndoRedoFinished();
            obj->setStatus(ObjectStatus::PendingTransactionUpdate, false);
        }
    }

    restoreTransactionFileState(mRedoTransactions.back()->getID(), false);
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back({CollaborationDeferredNotificationKind::Undo});
    }
    else {
        signalUndo(*this);
    }
    emitCollaborationBecameStable();

    return true;
}

bool Document::redo(const int id)
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this, id] { return redo(id); });
    }
    return collaborationService().redoCompatibilityTransaction(id);
}

bool Document::redoCompatibilityTransactionImpl(const int id)
{
    ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(*this);
    ExternalSourceAdmission<DocumentCollaborationService::LifecyclePin> dependentAdmission(
        *this,
        [](Document& dependent) -> std::recursive_mutex& {
            return dependent.collaborationCommitMutex();
        },
        [](const Document& dependent) {
            return dependent.collaborationLifecycleMutationBlocked()
                || dependent.d->collaborationCommitNotificationBarrier;
        }, true);

    if (id != 0) {
        const auto it = mRedoMap.find(id);
        if (it == mRedoMap.end()) {
            return false;
        }
        while (!mRedoTransactions.empty() && mRedoTransactions.back() != it->second) {
            if (!redoCompatibilityTransactionImpl(0)) {
                return false;
            }
        }
    }

    if (d->activeUndoTransaction) {
        _commitTransaction(true);
    }

    if (mRedoTransactions.empty()) { return false; }

    // undo
    Transaction* currentRedo = mRedoTransactions.back();
    auto* pendingUndo = new Transaction(currentRedo->getID());
    pendingUndo->Name = currentRedo->Name;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        d->activeUndoTransaction = pendingUndo;
    }

    // do the redo
    {
        Base::FlagToggler<bool> flag(d->undoing);
        currentRedo->apply(*this, true);

        Transaction* retiredRedo = nullptr;
        {
            std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
            mUndoMap[d->activeUndoTransaction->getID()] = d->activeUndoTransaction;
            mUndoTransactions.push_back(d->activeUndoTransaction);
            d->activeUndoTransaction = nullptr;
            d->bookedTransaction = 0;

            retiredRedo = mRedoTransactions.back();
            mRedoMap.erase(retiredRedo->getID());
            mRedoTransactions.pop_back();
        }
        delete retiredRedo;
    }

    for (const auto& obj : d->objectArray) {
        if (obj->testStatus(ObjectStatus::PendingTransactionUpdate)) {
            obj->onUndoRedoFinished();
            obj->setStatus(ObjectStatus::PendingTransactionUpdate, false);
        }
    }

    restoreTransactionFileState(mUndoTransactions.back()->getID(), true);
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back({CollaborationDeferredNotificationKind::Redo});
    }
    else {
        signalRedo(*this);
    }
    emitCollaborationBecameStable();
    return true;
}

Base::ScopeGuard Document::setDefiningTransaction()
{
    d->definingTransaction = true;
    return Base::ScopeGuard([this]() {
        d->definingTransaction = false;
    });
}

void Document::changePropertyOfObject(TransactionalObject* obj,
                                      const Property* prop,
                                      const std::function<void()>& changeFunc)
{
    if (!prop || !obj || !obj->isAttachedToDocument()) {
        return;
    }
    int bookedToOpen = NullTransaction;
    if (!isPerformingTransaction() && (!testStatus(Restoring) || testStatus(Importing))) {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        if (!d->activeUndoTransaction) {
            if (d->bookedTransaction == NullTransaction) {
                d->bookedTransaction = GetApplication().getGlobalTransaction();
            }
            else {
                bookedToOpen = d->bookedTransaction;
            }
        }
    }
    if (bookedToOpen != NullTransaction) {
        static_cast<void>(collaborationService().openMutationTransaction(
            GetApplication().getTransactionName(bookedToOpen),
            bookedToOpen));
    }
    bool hasActiveTransaction = false;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        hasActiveTransaction = d->activeUndoTransaction != nullptr && !d->rollback;
    }
    if (hasActiveTransaction) {
        changeFunc();
    }
}

void Document::renamePropertyOfObject(TransactionalObject* obj,
                                      const Property* prop, const char* oldName)
{
    changePropertyOfObject(obj, prop, [this, obj, prop, oldName]() {
        d->activeUndoTransaction->renameProperty(obj, prop, oldName);
    });
    if (dynamicPropertySchemaAffectsPersistence(prop)) {
        markFileChange(obj->isDerivedFrom<DocumentObject>() ? DocumentFileChange::Model
                                                            : DocumentFileChange::Appearance);
    }
}

void Document::arrangeMovePropertyOfObject(TransactionalObject* obj,
                                           const Property* prop,
                                           TransactionalObject* targetObj,
                                           Property* newProp)
{
    changePropertyOfObject(obj, prop, [this, obj, prop, targetObj, newProp]() {
        d->activeUndoTransaction->arrangeMoveProperty(obj, prop, targetObj, newProp);
    });
}

void Document::addOrRemovePropertyOfObject(TransactionalObject* obj,
                                           const Property* prop, const bool add)
{
    changePropertyOfObject(obj, prop, [this, obj, prop, add]() {
        d->activeUndoTransaction->addOrRemoveProperty(obj, prop, add);
    });
    if (dynamicPropertySchemaAffectsPersistence(prop)) {
        markFileChange(obj->isDerivedFrom<DocumentObject>() ? DocumentFileChange::Model
                                                            : DocumentFileChange::Appearance);
    }
}

bool Document::isPerformingTransaction() const
{
    return d->undoing || d->rollback;
}

std::vector<std::string> Document::getAvailableUndoNames() const
{
    std::vector<std::string> vList;
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (d->activeUndoTransaction) {
        vList.push_back(d->activeUndoTransaction->Name);
    }
    for (auto It = mUndoTransactions.rbegin(); It != mUndoTransactions.rend(); ++It) {
        vList.push_back((*It)->Name);
    }
    return vList;
}

bool Document::undoStackRecordsProperty(const TransactionalObject* object,
                                        const char* propertyName) const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (d->activeUndoTransaction && d->activeUndoTransaction->recordsProperty(object, propertyName)) {
        return true;
    }
    for (const Transaction* transaction : mUndoTransactions) {
        if (transaction && transaction->recordsProperty(object, propertyName)) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> Document::getAvailableRedoNames() const
{
    std::vector<std::string> vList;
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    for (auto It = mRedoTransactions.rbegin();
         It != mRedoTransactions.rend();
         ++It) {
        vList.push_back((*It)->Name);
    }
    return vList;
}

int Document::openTransaction(TransactionName name, int tid) // NOLINT
{
    if (MainThreadSignalConfig::hasHooks() && !isCollaborationOwnerThread()) {
        if (!d->executionLane || !DocumentWouldBlock::isGuiThread()) {
            throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
        }
        return d->executionLane->dispatchToOwner(
            [this, name = std::move(name), tid]() mutable {
                return openTransaction(std::move(name), tid);
            });
    }
    return collaborationService().openCompatibilityTransaction(std::move(name), tid);
}

int Document::openCompatibilityTransactionImpl(TransactionName name, int tid)
{
    ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(*this);

    if (tid != NullTransaction && tid == d->bookedTransaction) {
        return tid; // Early exit without warning
    }
    if (isTransactionLocked()) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Transaction locked, ignore new transaction '" << name.name << "'");
        }
        return 0;
    }
    if (isPerformingTransaction() || d->committing) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot open transaction while transacting");
        }
        return 0;
    }
    if (name.name.empty()) {
        name.name = "<empty>";
    }
    return setActiveTransaction(name, tid);
}
int Document::openTransaction(std::string name, int tid)
{
    return openTransaction(TransactionName {.name = name, .temporary = false}, tid);
}

int Document::_openTransaction(
    std::string name,
    int id,
    const bool preserveRedoHistory)
{
    ensureCollaborationTransactionControlAllowed();
    if (isTransactionLocked() && id != d->bookedTransaction) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Transaction locked, ignore new transaction '" << name << "'");
        }
    }
    if (isPerformingTransaction() || d->committing) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot open transaction while transacting");
        }
        return 0;
    }

    // Avoid recursive calls that is possible while
    // clearing the redo transactions and will cause
    // a double deletion of some transaction and thus
    // a segmentation fault
    if (d->opentransaction) {
        return 0;
    }
    Base::FlagToggler<> flag(d->opentransaction);

    if ((id != 0) && mUndoMap.find(id) != mUndoMap.end()) {
        throw Base::RuntimeError("invalid transaction id");
    }
    if (d->activeUndoTransaction) {
        _commitTransaction(true);
    }
    if (!preserveRedoHistory) {
        _clearRedos();
    }

    if (d->collaborationCommitNotificationBarrier
        && d->collaborationBoundaryTransactionId != 0) {
        d->collaborationBoundaryConsumed = true;
        beginCollaborationCommitNotificationBarrier();
    }

    // When id == 0, this creates a new id
    // for instance, when there is no global transaction
    // from the application to stick to
    auto* newTransaction = new Transaction(id);
    if (name.empty()) {
        name = "<empty>";
    }
    newTransaction->Name = name;
    id = newTransaction->getID();
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        d->activeUndoTransaction = newTransaction;
        mUndoMap[id] = newTransaction;
    }
    d->activeTransactionFileChanges.reset();

    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationBoundaryTransactionId = id;
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::OpenTransaction,
             nullptr,
             nullptr,
             name});
    }
    else {
        signalOpenTransaction(*this, name);
    }

    Document* transactionInitiator = GetApplication().transactionInitiator(id);
    if (transactionInitiator && transactionInitiator != this && !transactionInitiator->hasPendingTransaction()) {
        std::string aname = std::format("-> {}", d->activeUndoTransaction->Name);
        FC_LOG("auto transaction " << getName() << " -> " << transactionInitiator->getName());
        static_cast<void>(transactionInitiator->collaborationService().openMutationTransaction(
            std::move(aname),
            id));
    }
    return id;
}

void Document::renameTransaction(const std::string& name, const int id) const
{
    ensureCollaborationTransactionControlAllowed();
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (!name.empty() && d->activeUndoTransaction && d->activeUndoTransaction->getID() == id) {
        if (boost::starts_with(d->activeUndoTransaction->Name, "-> ")) {
            d->activeUndoTransaction->Name.resize(3);
        }
        else {
            d->activeUndoTransaction->Name.clear();
        }
        d->activeUndoTransaction->Name += name;
    }
}
int Document::setActiveTransaction(TransactionName name, int tid)
{
    return collaborationService().setActiveCompatibilityTransaction(std::move(name), tid);
}

int Document::setActiveCompatibilityTransactionImpl(TransactionName name, int tid)
{
    ensureCollaborationTransactionControlAllowed();
    // Probably a group transaction situation
    if (tid != NullTransaction) {
        if (!GetApplication().transactionIsActive(tid)) {
            FC_LOG("Could not set active transaction to inactive ID");
            return NullTransaction;
        }
        if (d->bookedTransaction != NullTransaction && d->bookedTransaction != tid && !_commitTransaction(true)) {
            FC_LOG("Could not book transaction for document");
            return NullTransaction;
        }
        d->bookedTransaction = tid;

        if (GetApplication().transactionTmpName(d->bookedTransaction)) {
            GetApplication().setTransactionName(d->bookedTransaction, name);
        }
        return d->bookedTransaction;
    }

    // Rename the transaction if it had a tmp name
    if (d->bookedTransaction != NullTransaction && GetApplication().transactionTmpName(d->bookedTransaction)) {
        GetApplication().setTransactionName(d->bookedTransaction, name);
        return d->bookedTransaction;
    }
    if (d->bookedTransaction != NullTransaction && !_commitTransaction(true)) {
        FC_LOG("Could not book transaction for document");
        return NullTransaction;
    }
    d->bookedTransaction = Transaction::getNewID();

    GetApplication().setTransactionDescription(d->bookedTransaction, TransactionDescription {.initiator = this, .name = name});
    return d->bookedTransaction;
}

void Document::lockTransaction()
{
    ensureCollaborationTransactionControlAllowed();
    lockTransactionInternal();
}

void Document::lockTransactionInternal()
{
    d->TransactionLock.fetch_add(1, std::memory_order_acq_rel);
}
void Document::unlockTransaction()
{
    if (collaborationNotificationsReplaying()) {
        return;
    }
    ensureCollaborationTransactionControlAllowed();
    unlockTransactionInternal();
}

void Document::unlockTransactionInternal()
{
    if (d->TransactionLock.load(std::memory_order_acquire) > 0) {
        d->TransactionLock.fetch_sub(1, std::memory_order_acq_rel);
    }
}

Document::InternalTransactionLockScope::InternalTransactionLockScope(Document& document)
    : _document(document)
{
    _document.lockTransactionInternal();
}

Document::InternalTransactionLockScope::~InternalTransactionLockScope()
{
    _document.unlockTransactionInternal();
}

Document::CloseExclusionScope::CloseExclusionScope(Document& document)
    : _document(document)
{
    _document.d->closeExclusionDepth.fetch_add(1, std::memory_order_acq_rel);
}

Document::CloseExclusionScope::~CloseExclusionScope()
{
    const auto previous = _document.d->closeExclusionDepth.fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 0) {
        // A mismatch means a scope was destroyed twice. Restore the count
        // instead of wrapping; no close can act on this error state.
        _document.d->closeExclusionDepth.fetch_add(1, std::memory_order_release);
    }
}

bool Document::isTransactionLocked() const
{
    return d->TransactionLock.load(std::memory_order_acquire) > 0;
}
bool Document::transacting() const
{
    return isPerformingTransaction() || d->committing;
}

void Document::_checkTransaction(DocumentObject* pcDelObj, const Property* What, int line)
{
    // Visibility sync and other observer echoes during replay must not open a
    // transaction. ensureCollaborationTransactionControlAllowed() would throw,
    // and a booked global transaction is how that echo reaches openTransaction().
    if (d->collaborationReplayingNotifications.load(std::memory_order_acquire)) {
        return;
    }
    // if no transaction open, open one!
    if (isPerformingTransaction() || d->activeUndoTransaction) {
        return;
    }

    if (!testStatus(Restoring) || testStatus(Importing)) {

        // Priority to a transaction that has been booked
        // explicitly for this document, it there are none
        // get a sticky transaction from application
        if (!d->bookedTransaction) {
            d->bookedTransaction = GetApplication().getGlobalTransaction();
        }

        if (d->bookedTransaction != NullTransaction) {
            std::string name = GetApplication().getTransactionName(d->bookedTransaction);
            bool ignore = false;
            if (What && What->testStatus(Property::NoModify)) {
                ignore = true;
            }
            if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
                if (What) {
                    FC_LOG((ignore ? "ignore" : "auto")
                            << " transaction (" << line << ") '" << What->getFullName());
                }
                else {
                    FC_LOG((ignore ? "ignore" : "auto") << " transaction (" << line << ") '"
                                                        << name << "' in " << getName());
                }
            }
            if (!ignore) {
                static_cast<void>(
                    collaborationService().openMutationTransaction(name, d->bookedTransaction));
            }
            return;
        }
    }
    if (!pcDelObj) {
        return;
    }
    // When the object is going to be deleted we have to check if it has already been added
    // to the undo transactions
    std::list<Transaction*>::iterator it;
    for (it = mUndoTransactions.begin(); it != mUndoTransactions.end(); ++it) {
        if ((*it)->hasObject(pcDelObj)) {
            static_cast<void>(collaborationService().openMutationTransaction("Delete", 0));
            break;
        }
    }
}

void Document::_clearRedos()
{
    ensureCollaborationTransactionControlAllowed();
    if (isPerformingTransaction() || d->committing) {
        FC_ERR("Cannot clear redo while transacting");
        return;
    }

    Internal::PreparedLabelReferenceUpdates::invalidateRedos(*this);
}

void Document::commitTransaction() // NOLINT
{
    if (MainThreadSignalConfig::hasHooks() && !isCollaborationOwnerThread()) {
        if (!d->executionLane || !DocumentWouldBlock::isGuiThread()) {
            throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
        }
        return d->executionLane->dispatchToOwner([this] { commitTransaction(); });
    }
    collaborationService().commitCompatibilityTransaction();
}

void Document::commitCompatibilityTransactionImpl()
{
    ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(*this);

    if (isPerformingTransaction() || d->committing) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot commit transaction while transacting");
        }
        return;
    }

    if (d->activeUndoTransaction) {
        // This will iterate over all documents and ask them to
        // commit their transaction if their ID matches
        GetApplication().commitTransaction(d->activeUndoTransaction->getID());
    } else {
        const bool wasRecoveryWriteBlocked = transactionStateBlocksRecoveryWrite(*d);
        d->bookedTransaction = 0; // Reset booked transaction even if it was not used
        if (wasRecoveryWriteBlocked) {
            emitCollaborationBecameStable();
        }
    }
}

bool Document::_commitTransaction(const bool notify, const bool retainUndoHistory)
{
    ensureCollaborationTransactionControlAllowed();
    if (isPerformingTransaction()) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot commit transaction while transacting");
        }
        return false;
    }
    if (d->committing) {
        // for a recursive call return without printing a warning
        return false;
    }

    d->bookedTransaction = 0;
    bool committed = false;
    if (d->activeUndoTransaction) {
        {
            Base::FlagToggler<> flag(d->committing);
            Application::TransactionSignaller signaller(false, true);
            const int id = d->activeUndoTransaction->getID();

            if (retainUndoHistory && d->activeTransactionFileChanges
                && !d->collaborationCommitNotificationBarrier) {
                d->transactionFileChanges[id] = *d->activeTransactionFileChanges;
            }
            if (!d->activeUndoTransaction->isEmpty()
                || d->activeTransactionFileChanges || d->transactionFileChanges.contains(id)) {
                Internal::PreparedLabelReferenceUpdates::noteMutation(*this);
            }
            d->activeTransactionFileChanges.reset();

            if (d->nestedCommitParked) {
                // A nested commit: the caller already had a transaction open,
                // so this one is part of that step rather than an undo entry of
                // its own. Fold it into the parked transaction and leave the
                // reinstatement to the guard that parked it, so one undo step
                // covers both. A caller that only had a booking gets this
                // transaction as its own. This has to be tested before
                // !retainUndoHistory below: commitRecompute() always passes
                // retainUndoHistory == false together with a parked nested
                // commit, so checking !retainUndoHistory first would take that
                // branch instead and discard the nested commit's undo records
                // outright rather than fold them into the caller's.
                if (d->parkedNestedTransaction) {
                    const bool retainCancelledObjects =
                        d->collaborationCommitNotificationBarrier;
                    if (retainCancelledObjects && d->collaborationPreparedUndoSlot.empty()) {
                        throw Base::RuntimeError("collaboration commit finalization was not prepared");
                    }
                    Transaction* active = nullptr;
                    {
                        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                        active = d->activeUndoTransaction;
                        d->activeUndoTransaction = nullptr;
                        mUndoMap.erase(id);
                    }
                    // The records move to the parent, so the notifications
                    // that name them follow.
                    discardTransactionFileState(id);
                    retargetCollaborationTransactionNotifications(active, d->parkedNestedTransaction);
                    active->mergeInto(*d->parkedNestedTransaction, retainCancelledObjects);
                    if (retainCancelledObjects && !active->isEmpty()) {
                        // Only cancelled removals remain in the nested record.
                        // Retire them with the same owner as a non-history
                        // recompute, after deletion replay has cleared the GUI.
                        d->collaborationPreparedUndoSlot.front() = active;
                    }
                    else {
                        delete active;
                    }
                }
                else if (!d->activeUndoTransaction->isEmpty()) {
                    // Nothing to fold into: the caller only had a booking, so
                    // this transaction becomes the caller's and must keep its
                    // undo-map registration and file state rather than have
                    // them discarded here. nestedCommitTransactionId() minted
                    // it under the booked id precisely so that
                    // activeUndoTransaction->getID() == bookedTransaction
                    // holds again once the guard restores it.
                    assert(d->activeUndoTransaction->getID() == d->parkedNestedBookedTransaction);
                    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                    d->parkedNestedTransaction = d->activeUndoTransaction;
                    d->activeUndoTransaction = nullptr;
                }
                else {
                    // Nothing was recorded. Adopting an empty transaction
                    // would defeat openTransaction()'s laziness and push an
                    // empty undo entry, so retire it and leave the caller
                    // with the bare booking it arrived with.
                    Transaction* active = nullptr;
                    {
                        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                        active = d->activeUndoTransaction;
                        d->activeUndoTransaction = nullptr;
                        mUndoMap.erase(id);
                    }
                    retargetCollaborationTransactionNotifications(active, nullptr);
                    discardTransactionFileState(id);
                    delete active;
                }
            }
            else if (
                !retainUndoHistory
                || (d->collaborationCommitNotificationBarrier && d->activeUndoTransaction->isEmpty()
                    && !d->transactionFileChanges.contains(id))
            ) {
                // Redo restoration is decided at boundary finalization, using
                // the mutation ledger as well as native transaction records.
                // Native compatibility commits eagerly create a transaction,
                // even when the callback only reads. Keep a file-only change,
                // but retire empty records so one undo reaches the real edit.
                // The transaction does not enter undo history. Keep deferred
                // records from naming it after its undo-map registration is
                // removed, whether it retires now or after replay.
                if (d->collaborationCommitNotificationBarrier
                    && d->collaborationPreparedUndoSlot.empty()) {
                    throw Base::RuntimeError("collaboration commit finalization was not prepared");
                }
                Transaction* active = nullptr;
                {
                    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                    active = d->activeUndoTransaction;
                    d->activeUndoTransaction = nullptr;
                    mUndoMap.erase(id);
                }
                retargetCollaborationTransactionNotifications(active, nullptr);
                discardTransactionFileState(id);
                if (d->collaborationCommitNotificationBarrier) {
                    // Recompute does not retain undo history. Keep its retiring
                    // transaction in the prepared slot until deletion replay has
                    // cleared Selection and the GUI's view providers instead of
                    // destroying its removed objects here.
                    d->collaborationPreparedUndoSlot.front() = active;
                }
                else {
                    delete active;
                }
            }
            else if (d->collaborationCommitNotificationBarrier) {
                if (d->collaborationPreparedUndoSlot.empty()) {
                    throw Base::RuntimeError("collaboration commit finalization was not prepared");
                }
                std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                d->collaborationPreparedUndoSlot.front() = d->activeUndoTransaction;
                mUndoTransactions.splice(
                    mUndoTransactions.end(),
                    d->collaborationPreparedUndoSlot,
                    d->collaborationPreparedUndoSlot.begin()
                );
                d->activeUndoTransaction = nullptr;
            }
            else {
                std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                mUndoTransactions.push_back(d->activeUndoTransaction);
                d->activeUndoTransaction = nullptr;
            }

            // check the stack for the limits
            if (retainUndoHistory && !d->collaborationCommitNotificationBarrier) {
                Transaction* evictedUndo = nullptr;
                int evictedUndoId = 0;
                {
                    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                    if (mUndoTransactions.size() > d->UndoMaxStackSize) {
                        evictedUndo = mUndoTransactions.front();
                        evictedUndoId = evictedUndo->getID();
                        mUndoMap.erase(evictedUndoId);
                        mUndoTransactions.pop_front();
                    }
                }
                if (evictedUndo) {
                    discardTransactionFileState(evictedUndoId);
                    delete evictedUndo;
                }
            }
            if (d->collaborationCommitNotificationBarrier) {
                d->collaborationDeferredNotifications.push_back(
                    {CollaborationDeferredNotificationKind::CommitTransaction});
            }
            else {
                signalCommitTransaction(*this);
            }

            // commitTransaction() may call again _commitTransaction()
            if (notify) {
                GetApplication().commitTransaction(id);
            }
        }
        committed = true;
    }
    if (committed) {
        if (d->collaborationCommitNotificationBarrier) {
            d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::BecameStable});
        }
        else {
            emitCollaborationBecameStable();
        }
    }
    return true;
}

void Document::abortTransaction() const
{
    if (MainThreadSignalConfig::hasHooks() && !isCollaborationOwnerThread()) {
        if (!d->executionLane || !DocumentWouldBlock::isGuiThread()) {
            throw DocumentWouldBlock("transaction control from a foreign thread is unavailable in the GUI");
        }
        return d->executionLane->dispatchToOwner([this] { abortTransaction(); });
    }
    const_cast<Document*>(this)->collaborationService().abortCompatibilityTransaction();
}

void Document::abortCompatibilityTransactionImpl() const
{
    ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(*this);

    if (isPerformingTransaction() || d->committing) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot abort transaction while transacting");
        }
        return;
    }
    if (d->activeUndoTransaction) {
        GetApplication().abortTransaction(d->activeUndoTransaction->getID());
    } else {
        const bool wasRecoveryWriteBlocked = transactionStateBlocksRecoveryWrite(*d);
        d->bookedTransaction = 0; // Reset booked transaction even if it was not used
        if (wasRecoveryWriteBlocked) {
            emitCollaborationBecameStable();
        }
    }
}

void Document::_abortTransaction()
{
    ensureCollaborationTransactionControlAllowed();
    if (isPerformingTransaction() || d->committing) {
        if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
            FC_WARN("Cannot abort transaction while transacting");
        }
    }

    d->bookedTransaction = 0;
    bool aborted = false;
    if (d->activeUndoTransaction) {
        {
            const auto previousState = getFileChangeState();
            const auto previousChanges = getPendingFileChanges();
            const bool previousFailure = d->lastCanonicalSaveFailed;
            const auto transactionFileChanges = d->activeTransactionFileChanges;
            Base::FlagToggler<bool> flag(d->rollback);
            Application::TransactionSignaller signaller(true, true);

            // applying the so far made changes
            d->activeUndoTransaction->apply(*this, false);

            // destroy the undo
            Transaction* abortedTransaction = nullptr;
            int transactionId = 0;
            {
                std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                abortedTransaction = d->activeUndoTransaction;
                transactionId = abortedTransaction->getID();
                mUndoMap.erase(transactionId);
                d->activeUndoTransaction = nullptr;
            }
            discardTransactionFileState(transactionId);
            delete abortedTransaction;
            if (transactionFileChanges) {
                d->fileChangeTokens.model.transactional = transactionFileChanges->before.model;
                d->fileChangeTokens.appearance.transactional =
                    transactionFileChanges->before.appearance;
                d->fileChangeTokens.compatibility.transactional =
                    transactionFileChanges->before.compatibility;
            }
            d->activeTransactionFileChanges.reset();
            emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure);
            if (d->collaborationCommitNotificationBarrier) {
                d->collaborationDeferredNotifications.push_back(
                    {CollaborationDeferredNotificationKind::AbortTransaction});
            }
            else {
                signalAbortTransaction(*this);
            }
        }
        aborted = true;
    }
    if (aborted) {
        if (d->collaborationCommitNotificationBarrier) {
            d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::BecameStable});
        }
        else {
            emitCollaborationBecameStable();
        }
    }
}

CollaborationRollbackResult Document::rollbackCollaborationTransaction() noexcept
{
    static_assert(noexcept(std::declval<std::unordered_set<std::string>&>().swap(
        std::declval<std::unordered_set<std::string>&>())));
    static_assert(noexcept(std::declval<std::unordered_set<DocumentObject*>&>().swap(
        std::declval<std::unordered_set<DocumentObject*>&>())));
    static_assert(noexcept(std::declval<std::vector<DocumentObjectT>&>().swap(
        std::declval<std::vector<DocumentObjectT>&>())));

    CollaborationRollbackResult result;
    std::size_t diagnosticSize = 0;
    const auto appendDiagnostic = [&](const char* stage, const char* detail = nullptr) noexcept {
        result.restored = false;
        if (diagnosticSize >= result.diagnostic.size() - 1) {
            return;
        }
        const int written = std::snprintf(result.diagnostic.data() + diagnosticSize,
                                          result.diagnostic.size() - diagnosticSize,
                                          "%s%s%s",
                                          diagnosticSize == 0 ? "" : "; ",
                                          stage,
                                          detail ? detail : "");
        if (written <= 0) {
            return;
        }
        diagnosticSize = std::min(result.diagnostic.size() - 1,
                                  diagnosticSize + static_cast<std::size_t>(written));
    };

    if (!d->activeUndoTransaction) {
        d->bookedTransaction = 0;
        return result;
    }

    Transaction* transaction = d->activeUndoTransaction;
    const auto previousFileState = getFileChangeState();
    const auto previousFileChanges = getPendingFileChanges();
    const bool previousSaveFailure = d->lastCanonicalSaveFailed;
    const auto transactionFileChanges = d->activeTransactionFileChanges;
    const int transactionId = transaction->getID();
    if (d->collaborationBoundaryConsumed
        || d->collaborationBoundaryTransactionId != transactionId) {
        appendDiagnostic("collaboration rollback snapshot does not belong to the active transaction");
        return result;
    }
    // Consume before checked apply: even a failed restore must never swap this
    // transaction's snapshot a second time. A new transaction captures its own.
    d->collaborationBoundaryConsumed = true;
    bool transactionRestoreSucceeded = true;
    bool boundaryStateRestored = false;
    {
        Base::FlagToggler<bool> transactionGrant(d->collaborationTransactionControlGranted,
                                                  false);
        Base::FlagToggler<bool> rollbackFlag(d->rollback);
        try {
            transaction->applyChecked(*this, false);
        }
        catch (const Base::Exception& exception) {
            transactionRestoreSucceeded = false;
            appendDiagnostic("checked transaction restore failed: ", exception.what());
        }
        catch (const std::exception& exception) {
            transactionRestoreSucceeded = false;
            appendDiagnostic("checked transaction restore failed: ", exception.what());
        }
        catch (...) {
            transactionRestoreSucceeded = false;
            appendDiagnostic("checked transaction restore failed with an unknown exception");
        }
    }

    if (transactionRestoreSucceeded) {
        const auto exactBoundaryMembership =
            d->objectArray.size() == d->collaborationBoundaryObjectOrder.size()
            && std::ranges::all_of(
                d->collaborationBoundaryObjectOrder,
                [&](const DocumentObject* object) {
                    return std::ranges::count(d->objectArray, object) == 1;
                });
        const auto activeObjectRestored = !d->collaborationBoundaryActiveObject
            || std::ranges::find(
                   d->collaborationBoundaryObjectOrder,
                   d->collaborationBoundaryActiveObject)
                != d->collaborationBoundaryObjectOrder.end();
        if (!exactBoundaryMembership || !activeObjectRestored) {
            appendDiagnostic("checked transaction restore changed the collaboration object boundary");
        }
        else {
            d->objectArray.swap(d->collaborationBoundaryObjectOrder);
            d->collaborationObjectIdentities.swap(
                d->collaborationBoundaryObjectIdentities);
            d->activeObject = d->collaborationBoundaryActiveObject;
            boundaryStateRestored = true;
        }
    }

    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        mUndoMap.erase(transactionId);
        d->activeUndoTransaction = nullptr;
    }
    discardTransactionFileState(transactionId);
    delete transaction;
    d->bookedTransaction = 0;
    d->activeTransactionFileChanges.reset();

    try {
        if (d->collaborationCommitNotificationBarrier) {
            d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::AbortTransaction});
        }
        else {
            signalAbortTransaction(*this);
        }
    }
    catch (const std::exception& exception) {
        appendDiagnostic("abort notification failed: ", exception.what());
    }
    catch (...) {
        appendDiagnostic("abort notification failed with an unknown exception");
    }

    if (transactionRestoreSucceeded) {
        // Like undo(): objects that rebuild derived state after a transaction
        // (a sketch re-solves) were only marked while it was applied. Without
        // this a sketch kept the failed attempt's malformed/conflicting
        // constraint report although its constraints were restored. The status
        // restore below resets the touch state this may leave behind.
        for (auto* object : d->objectArray) {
            if (!object || !object->testStatus(ObjectStatus::PendingTransactionUpdate)) {
                continue;
            }
            object->setStatus(ObjectStatus::PendingTransactionUpdate, false);
            try {
                object->onUndoRedoFinished();
            }
            catch (const std::exception& exception) {
                appendDiagnostic("post-rollback object update failed: ", exception.what());
            }
            catch (...) {
                appendDiagnostic("post-rollback object update failed with an unknown exception");
            }
        }
    }

    if (boundaryStateRestored) {
        // Swap the fully preallocated boundary snapshot back, then restore
        // the exact scheduler/status provenance for both eager and deferred
        // rollback. This covers NoTouch and pre-existing object errors without
        // allocating in the noexcept recovery path.
        d->_RecomputeLog.swap(d->collaborationBoundaryRecomputeLog);
        d->pendingRemove.swap(d->collaborationBoundaryPendingRemove);
        d->touchedObjs.swap(d->collaborationBoundaryTouchedObjects);
        for (auto& state : d->collaborationBoundaryObjectSchedulerStates) {
            if (!state.object) {
                continue;
            }
            state.object->StatusBits = std::bitset<32>(state.status);
            state.object->touchedProps.swap(state.touchedProperties);
            state.object->ExpressionEngine.StatusBits =
                std::bitset<32>(state.expressionStatus);
            const bool errorBefore =
                (state.status & (1UL << ObjectStatus::Error)) != 0;
            if (state.object->getStatus() != state.status
                || state.object->ExpressionEngine.isTouched()
                    != ((state.expressionStatus
                         & (1UL << Property::Touched)) != 0)
                || state.object->ExpressionEngine.getStatus()
                    != state.expressionStatus
                || state.object->isTouched() != state.touched
                || state.object->isError() != errorBefore) {
                appendDiagnostic("scheduler state could not be restored for object: ",
                                 state.object->getNameInDocument());
            }
        }
    }

    if (transactionFileChanges && result.restored) {
        d->fileChangeTokens.model.transactional = transactionFileChanges->before.model;
        d->fileChangeTokens.appearance.transactional =
            transactionFileChanges->before.appearance;
        d->fileChangeTokens.compatibility.transactional =
            transactionFileChanges->before.compatibility;
    }
    emitFileChangeStateIfChanged(
        previousFileState, previousFileChanges, previousSaveFailure);

    return result;
}

bool Document::hasPendingTransaction() const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    return d->activeUndoTransaction != nullptr;
}

int Document::getTransactionID(const bool undo, unsigned pos) const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (undo) {
        if (d->activeUndoTransaction) {
            if (pos == 0) {
                return d->activeUndoTransaction->getID();
            }
            --pos;
        }
        if (pos >= mUndoTransactions.size()) {
            return 0;
        }
        auto rit = mUndoTransactions.rbegin();
        for (; pos != 0U; ++rit, --pos) {
        }
        return (*rit)->getID();
    }
    if (pos >= mRedoTransactions.size()) {
        return 0;
    }
    auto rit = mRedoTransactions.rbegin();
    for (; pos != 0U; ++rit, --pos) {
    }
    return (*rit)->getID();
}
int Document::getBookedTransactionID() const
{
    return d->bookedTransaction;
}
bool Document::isTransactionEmpty() const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    return !d->activeUndoTransaction;
        // Transactions are now only created when there are actual changes.
        // Empty transaction is now significant for marking external changes. It
        // is used to match ID with transactions in external documents and
        // trigger undo/redo there.

        // return d->activeUndoTransaction->isEmpty();
}

static std::vector<DocumentRevisionPublicationRequest>
documentClearPublicationRequests(const Document& document,
                                 const std::vector<DocumentObject*>& objects);

void Document::clearDocument() // NOLINT
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Restricted,
        "Document::clearDocument");
    XLinkObjectTransition xlinkClear(*this);
    const auto clearPublication = documentClearPublicationRequests(*this, d->objectArray);
    d->activeObject = nullptr;

    if (!d->objectArray.empty()) {
        GetApplication().notifyDocumentPreDelete(*this);
        clearObjectDependenciesForDocumentTeardown();
        d->clearDocument();
        GetApplication().signalNewDocument(*this, false);
    }

    Base::FlagToggler<> flag(globalIsRestoring, false);

    setStatus(Document::PartialDoc, false);

    d->clearRecomputeLog();
    d->objectLabelManager.clear();
    d->objectArray.clear();
    d->objectMap.clear();
    d->objectNameManager.clear();
    d->objectIdMap.clear();
    d->lastObjectId = 0;

    if (!clearPublication.empty() && !collaborationRevisionPublicationSuppressed()) {
        static_cast<void>(d->collaborationRevisions.publish(clearPublication));
    }
    d->collaborationObjectIdentities.clear();
    markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
}


void Document::clearUndos()
{
    collaborationService().clearCompatibilityTransactionHistory();
}

void Document::clearCompatibilityTransactionHistoryImpl()
{
    ensureCollaborationTransactionControlAllowed();
    if (isPerformingTransaction() || d->committing) {
        FC_ERR("Cannot clear undos while transacting");
        return;
    }

    if (d->activeUndoTransaction) {
        _commitTransaction(true);
    }

    // When cleaning up the undo stack we must delete the transactions from front
    // to back because a document object can appear in several transactions but
    // once removed from the document the object can never ever appear in any later
    // transaction. Since the document object may be also deleted when the transaction
    // is deleted we must make sure not access an object once it's destroyed. Thus, we
    // go from front to back and not the other way round.
    std::list<Transaction*> retiredUndos;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        mUndoMap.clear();
        retiredUndos.splice(retiredUndos.end(), mUndoTransactions);
    }
    while (!retiredUndos.empty()) {
        discardTransactionFileState(retiredUndos.front()->getID());
        delete retiredUndos.front();
        retiredUndos.pop_front();
    }
    // while (!mUndoTransactions.empty()) {
    //     delete mUndoTransactions.back();
    //     mUndoTransactions.pop_back();
    // }

    _clearRedos();
    d->transactionFileChanges.clear();
}

bool Document::commitApplicationTransactionThroughCoordinator()
{
    return collaborationService().commitApplicationTransaction();
}

void Document::abortApplicationTransactionThroughCoordinator()
{
    collaborationService().abortApplicationTransaction();
}

int Document::getAvailableUndos(const int id) const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (id != 0) {
        const auto it = mUndoMap.find(id);
        if (it == mUndoMap.end()) {
            return 0;
        }
        int i = 0;
        if (d->activeUndoTransaction) {
            ++i;
            if (d->activeUndoTransaction->getID() == id) {
                return i;
            }
        }
        auto rit = mUndoTransactions.rbegin();
        for (; rit != mUndoTransactions.rend() && *rit != it->second; ++rit) {
            ++i;
        }
        assert(rit != mUndoTransactions.rend());
        return i + 1;
    }
    if (d->activeUndoTransaction) {
        return static_cast<int>(mUndoTransactions.size() + 1);
    }
    return static_cast<int>(mUndoTransactions.size());
}

int Document::getAvailableRedos(const int id) const
{
    std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
    if (id != 0) {
        const auto it = mRedoMap.find(id);
        if (it == mRedoMap.end()) {
            return 0;
        }
        int i = 0;
        for (auto rit = mRedoTransactions.rbegin(); *rit != it->second; ++rit) {
            ++i;
        }
        assert(i < static_cast<int>(mRedoTransactions.size()));
        return i + 1;
    }
    return static_cast<int>(mRedoTransactions.size());
}

unsigned int Document::getUndoMemSize() const
{
    return d->UndoMemSize;
}

void Document::setUndoLimit(const unsigned int UndoMemSize) // NOLINT
{
    ensureCollaborationTransactionControlAllowed();
    d->UndoMemSize = UndoMemSize;
}

void Document::setMaxUndoStackSize(const unsigned int UndoMaxStackSize) // NOLINT
{
    ensureCollaborationTransactionControlAllowed();
    d->UndoMaxStackSize = UndoMaxStackSize;
}

unsigned int Document::getMaxUndoStackSize() const
{
    return d->UndoMaxStackSize;
}

void Document::onBeforeChange(const Property* prop)
{
    ScopedDocumentMutation::check(*this);
    if (!d->collaborationCommitNotificationBarrier
        && !saveBookkeepingPropertySuppressed(*d, prop)) {
        Internal::PreparedLabelReferenceUpdates::noteMutation(*this);
    }
    if (prop == &Label) {
        oldLabel = Label.getValue();
    }
    if (saveBookkeepingPropertySuppressed(*d, prop)) {
        return;
    }
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::DocumentBeforeChange,
             nullptr,
             const_cast<Property*>(prop)});
    }
    else {
        signalBeforeChange(*this, *prop);
    }
}

#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
namespace App::Internal {
thread_local DocumentConstructionTestHook constructionTestHook = nullptr;
thread_local void* constructionTestContext = nullptr;
thread_local int constructionDirectoryOutcome = 0;
void setDocumentConstructionDirectoryOutcomeForTesting(int outcome) noexcept
{
    constructionDirectoryOutcome = outcome;
}
void setDocumentConstructionTestHook(DocumentConstructionTestHook hook, void* context) noexcept
{
    constructionTestHook = hook;
    constructionTestContext = context;
}
}
#endif

namespace {
// This scope is present only while a Document constructor runs. The path is
// copied before mkdir, so cleanup needs no allocation to discover its target.
struct ConstructionDirectory {
    Document* document;
    ConstructionDirectory* previous;
    struct Entry { std::string path; bool created = false; };
    std::vector<Entry> entries;
    explicit ConstructionDirectory(Document* doc) noexcept;
    ~ConstructionDirectory();
};
thread_local ConstructionDirectory* constructingDirectory = nullptr;
ConstructionDirectory::ConstructionDirectory(Document* doc) noexcept
    : document(doc), previous(constructingDirectory) { constructingDirectory = this; }
ConstructionDirectory::~ConstructionDirectory() { constructingDirectory = previous; }
}

void Document::onChanged(const Property* prop)
{
    const bool suppressBookkeepingProperty =
        saveBookkeepingPropertySuppressed(*d, prop);
    if (!suppressBookkeepingProperty) {
        Internal::PreparedLabelReferenceUpdates::noteMutation(*this);
        if (d->collaborationCommitNotificationBarrier && !d->rollback && !d->undoing) {
            d->collaborationUnrecordedDocumentChange = true;
        }
    }
    if (shouldTrackFileChange(prop)) {
        // App::Document itself is not a TransactionalObject. Its persistent
        // properties therefore stay dirty independently of any object
        // transaction that happens to be open.
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    else if (prop == &FileName && !suppressBookkeepingProperty
             && !d->suppressFileChangeTracking && !d->rollback
             && !d->undoing && !testStatus(Document::Restoring)
             && !testStatus(Document::Importing)) {
        // FileName is transient, but it selects the canonical save target.
        // Publish the path-bound state transition without minting a content
        // token, so restoring the prior canonical path can become clean again.
        emitFileChangeStateIfChanged(getFileChangeState(),
                                     getPendingFileChanges(),
                                     d->lastCanonicalSaveFailed,
                                     true);
    }

    if (!suppressBookkeepingProperty && d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::DocumentChanged,
             nullptr,
             const_cast<Property*>(prop)});
    }
    else if (!suppressBookkeepingProperty) {
        signalChanged(*this, *prop);
    }

    // the Name property is a label for display purposes
    if (prop == &Label && !suppressBookkeepingProperty) {
        Base::FlagToggler<> flag(globalIsRelabeling);
        publishDocumentRelabel(*this);
    }
    else if (prop == &ShowHidden) {
        GetApplication().signalShowHidden(*this);
    }
    else if (prop == &Uid) {
        std::string new_dir =
            getTransientDirectoryName(this->Uid.getValueStr(), this->FileName.getStrValue());
        std::string old_dir = this->TransientDir.getStrValue();
        Base::FileInfo TransDirNew(new_dir);
        Base::FileInfo TransDirOld(old_dir);
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
        if (Internal::constructionTestHook && constructingDirectory
            && constructingDirectory->document == this)
            Internal::constructionTestHook(*this, 3, new_dir.c_str(), Internal::constructionTestContext);
#endif
        // this directory should not exist
        if (!TransDirNew.exists()) {
            if (TransDirOld.exists()) {
                if (!TransDirOld.renameFile(new_dir.c_str())) {
                    Base::Console().warning("Failed to rename '{}' to '{}'\n",
                                            old_dir,
                                            new_dir);
                }
                else {
                    this->TransientDir.setValue(new_dir);
                }
            }
            else {
                bool available = false;
                auto* owner = constructingDirectory;
                if (owner && owner->document == this) {
                    // Create the parent first, then claim the final component
                    // atomically. createDirectories() alone reports an existing
                    // directory as success and cannot prove ownership.
                    owner->entries.push_back({new_dir, false});
                    Base::FileInfo parent(TransDirNew.dirPath());
                    if (parent.createDirectories() || parent.exists()) {
                        std::error_code error;
                        bool created = false;
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
                        if (Internal::constructionTestHook)
                            Internal::constructionTestHook(*this, 6, new_dir.c_str(), Internal::constructionTestContext);
                        const int outcome = std::exchange(Internal::constructionDirectoryOutcome, 0);
                        if (outcome == 1) {
                            // Simulate a competing claim without touching its path.
                        }
                        else if (outcome == 2) {
                            error = std::make_error_code(std::errc::permission_denied);
                        }
                        else
#endif
                        {
                            created = fs::create_directory(Base::FileInfo::stringToPath(new_dir), error);
                        }
                        owner->entries.back().created = created;
                        available = created;
                        if (!created && (!error || error == std::errc::file_exists)) {
                            // A concurrent creator won the claim. Never adopt its path.
                            Base::Uuid id;
                            this->Uid.setValue(id);
                            return;
                        }
                    }
                }
                else {
                    available = TransDirNew.createDirectories();
                }
                if (!available) {
                    Base::Console().warning("Failed to create '{}'\n", new_dir);
                }
                else {
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
                    if (owner && owner->document == this && Internal::constructionTestHook)
                        Internal::constructionTestHook(*this, 4, new_dir.c_str(), Internal::constructionTestContext);
#endif
                    this->TransientDir.setValue(new_dir);
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
                    if (owner && owner->document == this && Internal::constructionTestHook)
                        Internal::constructionTestHook(*this, 5, new_dir.c_str(), Internal::constructionTestContext);
#endif
                }
            }
        }
        // when reloading an existing document the transient directory doesn't change
        // so we must avoid to generate a new uuid
        else if (TransDirNew.filePath() != TransDirOld.filePath()) {
            // make sure that the uuid is unique
            std::string uuid = this->Uid.getValueStr();
            Base::Uuid id;
            Base::Console().warning("Document with the UUID '{}' already exists, change to '{}'\n",
                                    uuid,
                                    id.getValue());
            // recursive call of onChanged()
            this->Uid.setValue(id);
        }
    }
    else if (prop == &UseHasher) {
        for (auto obj : d->objectArray) {
            auto geofeature = freecad_cast<GeoFeature*>(obj);
            if (geofeature && geofeature->getPropertyOfGeometry()) {
                geofeature->enforceRecompute();
            }
        }
    }
}

void Document::captureActiveTransactionProperty(const TransactionalObject* who,
                                                const Property* what)
{
    if (!who || !what || d->rollback || d->undoing) {
        return;
    }
    // openTransaction() only books an id. The transaction object is created
    // on the first recorded change. Status bits do not go through
    // onBeforeChange, so open that booked transaction here.
    if (!d->activeUndoTransaction) {
        _checkTransaction(nullptr, what, __LINE__);
    }
    if (d->activeUndoTransaction) {
        d->activeUndoTransaction->addObjectChange(who, what);
        d->activeUndoTransaction->noteSerializedStatus(who, what);
    }
}

void Document::captureInverseTransactionProperty(const TransactionalObject* who,
                                                   const Property* what,
                                                   bool restoreSerializedStatus)
{
    // Undo and redo apply one transaction while another records the inverse.
    // Snapshot first so Paste side effects cannot rewrite that record.
    if (!who || !what || d->rollback || !d->undoing || !d->activeUndoTransaction) {
        return;
    }
    d->activeUndoTransaction->addObjectChange(who, what);
    if (restoreSerializedStatus) {
        d->activeUndoTransaction->noteSerializedStatus(who, what);
    }
}

void Document::onBeforeChangeProperty(const TransactionalObject* Who, const Property* What)
{
    ScopedDocumentMutation::check(*this);
    // ViewProvider properties reach the owning App document here even though
    // their PropertyContainer is a GUI type.  Enforce before transaction
    // capture or the property's value change so a foreign document cannot
    // escape an atomic presentation rollback boundary.
    enforceAtomicPresentationMutationTarget(*this);
    if (!d->collaborationCommitNotificationBarrier) {
        Internal::PreparedLabelReferenceUpdates::noteMutation(*this);
    }
    if (Who->isDerivedFrom<DocumentObject>()) {
        if (d->collaborationCommitNotificationBarrier) {
            d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::ObjectBeforeChange,
                 const_cast<DocumentObject*>(static_cast<const DocumentObject*>(Who)),
                 const_cast<Property*>(What)});
        }
        else {
            signalBeforeChangeObject(*static_cast<const DocumentObject*>(Who), *What);
        }
    }
    if (!d->rollback && !globalIsRelabeling && !d->definingTransaction) {
        _checkTransaction(nullptr, What, __LINE__);
        if (d->activeUndoTransaction) {
            d->activeUndoTransaction->addObjectChange(Who, What);
        }
    }
}

void Document::onChangedProperty(const DocumentObject* Who, const Property* What)
{
    if (shouldTrackFileChange(What)) {
        markFileChange(What == &Who->Visibility ? DocumentFileChange::Appearance
                                               : DocumentFileChange::Model);
    }

    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::ObjectChanged,
             const_cast<DocumentObject*>(Who),
             const_cast<Property*>(What)});
    }
    else {
        signalChangedObject(*Who, *What);
    }
}

void Document::setTransactionMode(const int iMode) // NOLINT
{
    ensureCollaborationTransactionControlAllowed();
    d->iTransactionMode = iMode;
}

//--------------------------------------------------------------------------
// constructor
//--------------------------------------------------------------------------

Document::Document(const char* documentName, const char* documentLabel)
    : d(nullptr), myName(documentName)
{
    auto state = std::make_unique<DocumentP>();
    d = state.get();
    bool pythonWrapperCreated = false;
    ConstructionDirectory directory(this);
    try {
    d->fileNameState = std::make_shared<Internal::DocumentFileNameState>(
        myName, documentLabel ? documentLabel : "");
    d->collaborationService.reset(new DocumentCollaborationService(*this));
    d->collaborationService->lifetimeGate()->fileNameState = d->fileNameState;
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
    if (Internal::constructionTestHook)
        Internal::constructionTestHook(*this, 1, nullptr, Internal::constructionTestContext);
#endif
    d->recomputeCoordinator.reset(new DocumentRecomputeCoordinator(*d->collaborationService));
    // Remark: In a constructor we should never increment a Python object as we cannot be sure
    // if the Python interpreter gets a reference of it. E.g. if we increment but Python don't
    // get a reference then the object wouldn't get deleted in the destructor.
    // So, we must increment only if the interpreter gets a reference.
    // Remark: We force the document Python object to own the DocumentPy instance, thus we don't
    // have to care about ref counting any more.
    setAutoCreated(false);
    Base::PyGILStateLocker lock;
    d->DocumentPythonObject = Py::Object(new DocumentPy(this), true);
    pythonWrapperCreated = true;
#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
    if (Internal::constructionTestHook)
        Internal::constructionTestHook(*this, 2, nullptr, Internal::constructionTestContext);
#endif

#ifdef FC_LOGUPDATECHAIN
    Console().log("+App::Document: {}\n", this);
#endif
    std::string CreationDateString = Base::Tools::currentDateTimeString();
    std::string Author = GetApplication()
                             .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
                             ->GetASCII("prefAuthor", "");
    std::string AuthorComp =
        GetApplication()
            .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
            ->GetASCII("prefCompany", "");
    ADD_PROPERTY_TYPE(Label, (documentLabel), 0, Prop_ReadOnly, "The name of the document");
    ADD_PROPERTY_TYPE(FileName,
                      (""),
                      0,
                      PropertyType(Prop_Transient | Prop_ReadOnly),
                      "The path to the file where the document is saved to");
    ADD_PROPERTY_TYPE(CreatedBy, (Author.c_str()), 0, Prop_None, "The creator of the document");
    ADD_PROPERTY_TYPE(CreationDate,
                      (CreationDateString.c_str()),
                      0,
                      Prop_ReadOnly,
                      "Date of creation");
    ADD_PROPERTY_TYPE(LastModifiedBy, (""), 0, Prop_None, 0);
    ADD_PROPERTY_TYPE(LastModifiedDate, ("Unknown"), 0, Prop_ReadOnly, "Date of last modification");
    ADD_PROPERTY_TYPE(Company,
                      (AuthorComp.c_str()),
                      0,
                      Prop_None,
                      "Additional tag to save the name of the company");
    ADD_PROPERTY_TYPE(UnitSystem, (""), 0, Prop_None, "Unit system to use in this project");
    // Set up the possible enum values for the unit system

    UnitSystem.setEnums(Base::UnitsApi::getDescriptions());
    // Get the preferences/General unit system as the default for a new document
    ParameterGrp::handle hGrpu =
        GetApplication().GetParameterGroupByPath("User parameter:BaseApp/Preferences/Units");
    UnitSystem.setValue(hGrpu->GetInt("UserSchema", 0));
    ADD_PROPERTY_TYPE(Comment, (""), 0, Prop_None, "Additional tag to save a comment");
    ADD_PROPERTY_TYPE(Meta, (), 0, Prop_None, "Map with additional meta information");
    ADD_PROPERTY_TYPE(Material, (), 0, Prop_None, "Map with material properties");
    // create the uuid for the document
    Base::Uuid id;
    ADD_PROPERTY_TYPE(Id, (""), 0, Prop_None, "ID of the document");
    ADD_PROPERTY_TYPE(Uid, (id), 0, Prop_ReadOnly, "UUID of the document");
    // A newly created document has no durable baseline. Constructor defaults
    // are its root state; structural/model edits advance tokens from here.
    d->canonicalSaveTokens = d->fileChangeTokens;

    // license stuff
    auto paramGrp {GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document")};
    auto index = static_cast<int>(paramGrp->GetInt("prefLicenseType", 0));
    auto name = "";
    std::string licenseUrl = "";
    if (index >= 0 && index < countOfLicenses) {
        name = licenseItems.at(index).at(posnOfFullName);
        auto url = licenseItems.at(index).at(posnOfUrl);
        licenseUrl = (paramGrp->GetASCII("prefLicenseUrl", url));
    }
    ADD_PROPERTY_TYPE(License, (name), 0, Prop_None, "License string of the Item");
    ADD_PROPERTY_TYPE(LicenseURL,
                      (licenseUrl.c_str()),
                      0,
                      Prop_None,
                      "URL to the license text/contract");
    ADD_PROPERTY_TYPE(ShowHidden,
                      (false),
                      0,
                      PropertyType(Prop_None),
                      "Whether to show hidden object items in the tree view");
    ADD_PROPERTY_TYPE(UseHasher,
                      (true),
                      0,
                      PropertyType(Prop_Hidden),
                      "Whether to use hasher on topological naming");

    // this creates and sets 'TransientDir' in onChanged()
    ADD_PROPERTY_TYPE(TransientDir,
                      (""),
                      0,
                      PropertyType(Prop_Transient | Prop_ReadOnly),
                      "Transient directory, where the files live while the document is open");
    ADD_PROPERTY_TYPE(Tip,
                      (nullptr),
                      0,
                      PropertyType(Prop_Transient),
                      "Link of the tip object of the document");
    ADD_PROPERTY_TYPE(TipName,
                      (""),
                      0,
                      PropertyType(Prop_Hidden | Prop_ReadOnly),
                      "Link of the tip object of the document");
    Uid.touch();
    d->suppressFileChangeTracking = false;
    state.release();
    }
    catch (...) {
        for (auto it = directory.entries.rbegin(); it != directory.entries.rend(); ++it) {
            if (it->created) {
                try {
                    Base::FileInfo(it->path).deleteDirectoryRecursive();
                }
                catch (...) {
                    // Preserve the original construction exception.
                }
            }
        }
        // This document was never published, so no admission can have begun.
        // Retained test/lifetime gate references must no longer expose it.
        if (auto* service = d->collaborationService.get()) {
            auto& app = GetApplication();
            auto gate = app.collaborationServiceLifetimeGate(*service);
            if (gate) {
                std::lock_guard guard(gate->mutex);
                gate->sealed = true;
                gate->document = nullptr;
            }
            app.unregisterCollaborationServiceLifetime(service);
        }
        // DocumentP owns the Python reference. Invalidate any retained wrapper
        // and release it while the GIL is held, before base members unwind.
        Base::PyGILStateLocker lock;
        if (pythonWrapperCreated) {
            static_cast<Base::PyObjectBase*>(d->DocumentPythonObject.ptr())->setInvalid();
        }
        state.reset();
        d = nullptr;
        throw;
    }
}

void Document::onPropertyStatusChanged(const Property& property, const unsigned long oldStatus)
{
    if (!d->suppressFileChangeTracking && !d->rollback && !d->undoing
        && !testStatus(Document::Restoring) && !testStatus(Document::Importing)
        && propertyStatusChangeAffectsPersistence(property, oldStatus)) {
        markFileChange(DocumentFileChange::Model, DocumentFileChangeOwnership::Sticky);
    }
    PropertyContainer::onPropertyStatusChanged(property, oldStatus);
}

Document::FileChangeTrackingScope::FileChangeTrackingScope(Document& owner)
    : document(owner)
    , previous(owner.d->suppressFileChangeTracking)
{
    document.d->suppressFileChangeTracking = true;
}

Document::FileChangeTrackingScope::~FileChangeTrackingScope()
{
    document.d->suppressFileChangeTracking = previous;
}

Document::~Document()
{
#ifdef FC_LOGUPDATECHAIN
    Console().log("-App::Document: {} {}\n", getName(), this);
#endif

    shutdownExecutionLane();

    try {
        clearUndos();
    }
    catch (const boost::exception&) {
    }

#ifdef FC_LOGUPDATECHAIN
    Console().log("-Delete Features of {} \n", getName());
#endif

    clearObjectDependenciesForDocumentTeardown();
    d->clearDocument();

    // Remark: The API of Py::Object has been changed to set whether the wrapper owns the passed
    // Python object or not. In the constructor we forced the wrapper to own the object so we need
    // not to dec'ref the Python object any more.
    // But we must still invalidate the Python object because it doesn't need to be
    // destructed right now because the interpreter can own several references to it.
    Base::PyGILStateLocker lock;
    auto* doc = static_cast<Base::PyObjectBase*>(d->DocumentPythonObject.ptr());
    // Call before decrementing the reference counter, otherwise a heap error can occur
    doc->setInvalid();

    // remove Transient directory
    try {
        const Base::FileInfo TransDir(TransientDir.getValue());
        TransDir.deleteDirectoryRecursive();
    }
    catch (const Base::Exception& e) {
        std::cerr << "Removing transient directory failed: " << e.what() << '\n';
    }
    delete d;
}

std::string Document::getTransientDirectoryName(const std::string& uuid,
                                                const std::string& filename) const
{
    // Create a directory name of the form: {ExeName}_Doc_{UUID}_{HASH}_{PID}
    std::stringstream out;
    QCryptographicHash hash(QCryptographicHash::Sha1);
#if QT_VERSION < QT_VERSION_CHECK(6, 3, 0)
    hash.addData(filename.c_str(), filename.size());
#else
    hash.addData(QByteArrayView(filename.c_str(), filename.size()));
#endif
    out << Application::getUserCachePath() << Application::getExecutableName() << "_Doc_"
        << uuid << "_" << hash.result().toHex().left(6).constData() << "_"
        << Application::uniqueInstanceId();
    return out.str();
}

//--------------------------------------------------------------------------
// Exported functions
//--------------------------------------------------------------------------

void Document::Save(Base::Writer& writer) const
{
    d->hashers.clear();
    addStringHasher(d->Hasher);

    writer.Stream() << R"(<Document SchemaVersion="4" ProgramVersion=")"
                    << Application::Config()["BuildVersionMajor"] << "."
                    << Application::Config()["BuildVersionMinor"] << "R"
                    << Application::Config()["BuildRevision"] << "\" FileVersion=\""
                    << writer.getFileVersion() << "\" StringHasher=\"1\">\n";

    writer.incInd();

    // NOTE: This differs from LS3 Code. Persisting this table
    //       forces the assertion in Writer.addFile(...): assert(!isForceXML()); to be removed
    //       see: https://github.com/FreeCAD/FreeCAD/issues/27489
    //
    // Original code in LS3:
    //       d->Hasher->setPersistenceFileName(0);
    d->Hasher->setPersistenceFileName("StringHasher.Table");

    for (const auto o : d->objectArray) {
        o->beforeSave();
    }
    beforeSave();

    d->Hasher->Save(writer);

    writer.decInd();

    PropertyContainer::Save(writer);

    // writing the features types
    writeObjects(d->objectArray, writer);
    writer.Stream() << "</Document>" << '\n';
}

void Document::Restore(Base::XMLReader& reader)
{
    d->hashers.clear();
    d->touchedObjs.clear();
    addStringHasher(d->Hasher);
    setStatus(Document::PartialDoc, false);

    reader.readElement("Document");
    const long scheme = reader.getAttribute<long>("SchemaVersion");
    reader.DocumentSchema = static_cast<int>(scheme);
    if (reader.hasAttribute("ProgramVersion")) {
        reader.ProgramVersion = reader.getAttribute<const char*>("ProgramVersion");
    }
    else {
        reader.ProgramVersion = "pre-0.14";
    }
    if (reader.hasAttribute("FileVersion")) {
        reader.FileVersion = static_cast<int>(reader.getAttribute<unsigned long>("FileVersion"));
    }
    else {
        reader.FileVersion = 0;
    }

    if (reader.hasAttribute("StringHasher")) {
        d->Hasher->Restore(reader);
    }
    else {
        d->Hasher->clear();
    }

    // When this document was created the FileName and Label properties
    // were set to the absolute path or file name, respectively. To save
    // the document to the file it was loaded from or to show the file name
    // in the tree view we must restore them after loading the file because
    // they will be overridden.
    // Note: This does not affect the internal name of the document in any way
    // that is kept in Application.
    const std::string FilePath = FileName.getValue();
    const std::string DocLabel = Label.getValue();

    // read the Document Properties, when reading in Uid the transient directory gets renamed
    // automatically
    PropertyContainer::Restore(reader);

    // We must restore the correct 'FileName' property again because the stored
    // value could be invalid.
    FileName.setValue(FilePath.c_str());
    Label.setValue(DocLabel.c_str());

    // SchemeVersion "2"
    if (scheme == 2) {
        // read the feature types
        reader.readElement("Features");
        for (auto i = 0; i < reader.getAttribute<long>("Count"); i++) {
            reader.readElement("Feature");
            string type = reader.getAttribute<const char*>("type");
            string name = reader.getAttribute<const char*>("name");
            try {
                addObject(type.c_str(), name.c_str(), /*isNew=*/false);
            }
            catch (Base::Exception&) {
                Base::Console().message("Cannot create object '{}'\n", name);
            }
        }
        reader.readEndElement("Features");

        // read the features itself
        reader.readElement("FeatureData");
        for (auto i = 0; i < reader.getAttribute<long>("Count"); i++) {
            reader.readElement("Feature");
            string name = reader.getAttribute<const char*>("name");
            DocumentObject* pObj = getObject(name.c_str());
            if (pObj) {  // check if this feature has been registered
                pObj->setStatus(ObjectStatus::Restore, true);
                pObj->Restore(reader);
                pObj->setStatus(ObjectStatus::Restore, false);
            }
            reader.readEndElement("Feature");
        }
        reader.readEndElement("FeatureData");
    }  // SchemeVersion "3" or higher
    else if (scheme >= 3) {
        // read the feature types
        readObjects(reader);

        // tip object handling. First the whole document has to be read, then we
        // can restore the Tip link out of the TipName Property:
        Tip.setValue(getObject(TipName.getValue()));
    }

    reader.readEndElement("Document");
}

void DocumentP::checkStringHasher(const Base::XMLReader& reader)
{
    if (reader.hasReadFailed("StringHasher.Table.txt")) {
        Base::Console().error(QT_TRANSLATE_NOOP(
            "Notifications",
            "\nIt is recommended that the user right-click the root of "
            "the document and select Mark to recompute.\n"
            "The user should then click the Refresh button in the main toolbar.\n"));
    }
}

std::pair<bool, int> Document::addStringHasher(const StringHasherRef& hasher) const
{
    if (!hasher) {
        return std::make_pair(false, 0);
    }
    auto ret =
        d->hashers.left.insert(HasherMap::left_map::value_type(hasher, static_cast<int>(d->hashers.size())));
    if (ret.second) {
        hasher->clearMarks();
    }
    return std::make_pair(ret.second, ret.first->second);
}

StringHasherRef Document::getStringHasher(const int idx) const
{
    StringHasherRef hasher;
    if (idx < 0) {
        if (UseHasher.getValue()) {
            return d->Hasher;
        }
        return hasher;
    }
    const auto it = d->hashers.right.find(idx);
    if (it == d->hashers.right.end()) {
        hasher = new StringHasher;
        d->hashers.right.insert(HasherMap::right_map::value_type(idx, hasher));
    }
    else {
        hasher = it->second;
    }
    return hasher;
}

struct DocExportStatus
{
    Document::ExportStatus status;
    std::set<const DocumentObject*> objs;
};

static DocExportStatus exportStatus;

// Exception-safe exporting status setter
class DocumentExporting
{
public:
    explicit DocumentExporting(const std::vector<DocumentObject*>& objs)
    {
        exportStatus.status = Document::Exporting;
        exportStatus.objs.insert(objs.begin(), objs.end());
    }

    ~DocumentExporting()
    {
        exportStatus.status = Document::NotExporting;
        exportStatus.objs.clear();
    }
};

// The current implementation choose to use a static variable for exporting
// status because we can be exporting multiple objects from multiple documents
// at the same time. I see no benefits in distinguish which documents are
// exporting, so just use a static variable for global status. But the
// implementation can easily be changed here if necessary.
Document::ExportStatus Document::isExporting(const DocumentObject* obj) const
{
    if (exportStatus.status != Document::NotExporting
        && ((obj == nullptr) || exportStatus.objs.find(obj) != exportStatus.objs.end())) {
        return exportStatus.status;
    }
    return Document::NotExporting;
}
ExportInfo Document::exportInfo() const
{
    return d->exportInfo;
}
void Document::setExportInfo(const ExportInfo& info)
{
    d->exportInfo = info;
}

void Document::exportObjects(const std::vector<DocumentObject*>& obj, std::ostream& out)
{

    DocumentExporting exporting(obj);
    d->hashers.clear();

    if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
        for (auto o : obj) {
            if (o && o->isAttachedToDocument()) {
                FC_LOG("exporting " << o->getFullName());
                if (!o->getPropertyByName("_ObjectUUID")) {
                    auto prop = static_cast<PropertyUUID*>(
                        o->addDynamicProperty("App::PropertyUUID",
                                              "_ObjectUUID",
                                              nullptr,
                                              nullptr,
                                              Prop_Output | Prop_Hidden));
                    prop->setValue(Base::Uuid::createUuid());
                }
            }
        }
    }

    Base::ZipWriter writer(out);
    writer.putNextEntry("Document.xml");
    writer.Stream() << "<?xml version='1.0' encoding='utf-8'?>" << '\n';
    writer.Stream() << R"(<Document SchemaVersion="4" ProgramVersion=")"
                    << Application::Config()["BuildVersionMajor"] << "."
                    << Application::Config()["BuildVersionMinor"] << "R"
                    << Application::Config()["BuildRevision"] << R"(" FileVersion="1">)"
                    << '\n';
    // Add this block to have the same layout as for normal documents
    writer.Stream() << "<Properties Count=\"0\">" << '\n';
    writer.Stream() << "</Properties>" << '\n';

    // writing the object types
    writeObjects(obj, writer);
    writer.Stream() << "</Document>" << '\n';

    // Hook for others to add further data.
    signalExportObjects(obj, writer);

    // write additional files
    writer.writeFiles();
    d->hashers.clear();
}

void Document::exportObjectsForIsolatedRecompute(
    const std::vector<DocumentObject*>& objects,
    std::ostream& out)
{
    DocumentExporting exporting(objects);
    d->hashers.clear();
    BOOST_SCOPE_EXIT_ALL(&) {
        d->hashers.clear();
    };

    Base::ZipWriter writer(out);
    writer.putNextEntry("Document.xml");
    writer.Stream() << "<?xml version='1.0' encoding='utf-8'?>\n"
                    << R"(<Document SchemaVersion="4" ProgramVersion=")"
                    << Application::Config()["BuildVersionMajor"] << "."
                    << Application::Config()["BuildVersionMinor"] << "R"
                    << Application::Config()["BuildRevision"] << R"(" FileVersion="1">)"
                    << '\n'
                    << "<Properties Count=\"0\">\n</Properties>\n";
    writeObjects(objects, writer);
    writer.Stream() << "</Document>\n";
    writer.writeFiles();
}

constexpr auto fcAttrDependencies {"Dependencies"};
constexpr auto fcElementObjectDeps {"ObjectDeps"};
constexpr auto fcAttrDepCount {"Count"};
constexpr auto fcAttrDepObjName {"Name"};
constexpr auto fcAttrDepAllowPartial {"AllowPartial"};
constexpr auto fcElementObjectDep {"Dep"};

void Document::writeObjectDeps(const std::vector<DocumentObject*>& objs,
                               Base::Writer& writer) const
{
    for (auto o : objs) {
        // clang-format off
        const auto& outList = o->getOutList(DocumentObject::OutListNoHidden |
                                            DocumentObject::OutListNoXLinked);
        // clang-format on

        auto objName = o->getNameInDocument();
        writer.Stream() << writer.ind()
                        << "<" << fcElementObjectDeps
                        << " " << fcAttrDepObjName << "=\""
                        << (objName ? objName : "") << "\" "
                        << fcAttrDepCount << "=\""
                        << outList.size();
        if (outList.empty()) {
            writer.Stream() << "\"/>\n";
            continue;
        }
        int partial = o->canLoadPartial();
        if (partial > 0) {
            writer.Stream() << "\" " << fcAttrDepAllowPartial << "=\"" << partial;
        }
        writer.Stream() << "\">\n";
        writer.incInd();
        for (auto dep : outList) {
            auto depName = dep ? dep->getNameInDocument() : "";
            writer.Stream() << writer.ind()
                            << "<" << fcElementObjectDep
                            << " " << fcAttrDepObjName << "=\""
                            << (depName ? depName : "") << "\"/>\n";
        }
        writer.decInd();
        writer.Stream() << writer.ind() << "</" << fcElementObjectDeps << ">\n";
    }
}

void Document::writeObjectType(const std::vector<DocumentObject*>& objs,
                               Base::Writer& writer) const
{
    for (auto it : objs) {
        writer.Stream() << writer.ind() << "<Object "
                        << "type=\"" << it->getTypeId().getName() << "\" "
                        << "name=\"" << it->getExportName() << "\" "
                        << "id=\"" << it->getID() << "\" ";

        // Only write out custom view provider types
        std::string viewType = it->getViewProviderNameStored();
        if (viewType != it->getViewProviderName()) {
            writer.Stream() << "ViewType=\"" << viewType << "\" ";
        }

        // See DocumentObjectPy::getState
        if (it->testStatus(ObjectStatus::Touch)) {
            writer.Stream() << "Touched=\"1\" ";
        }
        if (it->testStatus(ObjectStatus::Error)) {
            writer.Stream() << "Invalid=\"1\" ";
            auto desc = getErrorDescription(it);
            if (desc) {
                writer.Stream() << "Error=\"" << Property::encodeAttribute(desc) << "\" ";
            }
        }
        if (it->isFreezed()) {
            writer.Stream() << "Freeze=\"1\" ";
        }
        writer.Stream() << "/>\n";
    }
}

void Document::writeObjectData(const std::vector<DocumentObject*>& objs,
                               Base::Writer& writer) const
{
    // writing the features itself
    writer.Stream() << writer.ind() << "<ObjectData Count=\"" << objs.size() << "\">\n";

    writer.incInd();  // indentation for 'Object name'
    for (auto it : objs) {
        writer.Stream() << writer.ind() << "<Object name=\"" << it->getExportName() << "\"";
        if (it->hasExtensions()) {
            writer.Stream() << " Extensions=\"True\"";
        }

        writer.Stream() << ">\n";
        it->Save(writer);
        writer.Stream() << writer.ind() << "</Object>\n";
    }
    writer.decInd();  // indentation for 'Object name'

    writer.Stream() << writer.ind() << "</ObjectData>\n";
}

void Document::writeObjects(const std::vector<DocumentObject*>& objs,
                            Base::Writer& writer) const
{
    std::ostream& str = writer.Stream();

    // writing the features types
    writer.incInd();  // indentation for 'Objects count'
    str << writer.ind() << "<Objects Count=\"" << objs.size();
    if (!isExporting(nullptr)) {
        str << "\" " << fcAttrDependencies << "=\"1";
    }
    str << "\">\n";

    writer.incInd();  // indentation for 'Object type'

    if (!isExporting(nullptr)) {
        writeObjectDeps(objs, writer);
    }

    writeObjectType(objs, writer);

    writer.decInd();  // indentation for 'Object type'
    str << writer.ind() << "</Objects>\n";

    writeObjectData(objs, writer);
    writer.decInd();  // indentation for 'Objects count'

    // check for errors
    if (writer.hasFailed()) {
        std::cerr << "Output stream is in error state. As a result the "
                     "Document.xml file may be incomplete.\n";
        // reset the error flags to try to safe the data files
        writer.clear();
    }
}

struct DepInfo
{
    std::unordered_set<std::string> deps;
    int canLoadPartial = 0;
};

static void loadDeps(const std::string& name,
                      std::unordered_map<std::string, bool>& objs,
                      const std::unordered_map<std::string, DepInfo>& deps)
{
    const auto it = deps.find(name);
    if (it == deps.end()) {
        objs.emplace(name, true);
        return;
    }
    if (it->second.canLoadPartial != 0) {
        if (it->second.canLoadPartial == 1) {
            // canLoadPartial==1 means all its children will be created but not
            // restored, i.e. exists as if newly created object, and therefore no
            // need to load dependency of the children
            for (auto& dep : it->second.deps) {
                objs.emplace(dep, false);
            }
            objs.emplace(name, true);
        }
        else {
            objs.emplace(name, false);
        }
        return;
    }
    objs[name] = true;
    // If cannot load partial, then recurse to load all children dependency
    for (auto& dep : it->second.deps) {
        if (auto found = objs.find(dep); found != objs.end() && found->second) {
            continue;
        }
        loadDeps(dep, objs, deps);
    }
}

std::vector<DocumentObject*> Document::readObjects(Base::XMLReader& reader)
{
    d->touchedObjs.clear();
    bool keepDigits = testStatus(Document::KeepTrailingDigits);
    setStatus(Document::KeepTrailingDigits, !reader.doNameMapping());
    std::vector<DocumentObject*> objs;


    // read the object types
    reader.readElement("Objects");
    int Cnt = static_cast<int>(reader.getAttribute<long>("Count"));

    if (!reader.hasAttribute(fcAttrDependencies)) {
        d->partialLoadObjects.clear();
    }
    else if (!d->partialLoadObjects.empty()) {
        std::unordered_map<std::string, DepInfo> deps;
        for (int i = 0; i < Cnt; i++) {
            reader.readElement(fcElementObjectDeps);
            int dcount = static_cast<int>(reader.getAttribute<long>(fcAttrDepCount));
            if (dcount == 0) {
                continue;
            }
            auto& info = deps[reader.getAttribute<const char*>(fcAttrDepObjName)];
            if (reader.hasAttribute(fcAttrDepAllowPartial)) {
                info.canLoadPartial =
                    static_cast<int>(reader.getAttribute<long>(fcAttrDepAllowPartial));
            }
            for (int j = 0; j < dcount; ++j) {
                reader.readElement(fcElementObjectDep);
                const char* name = reader.getAttribute<const char*>(fcAttrDepObjName);
                if (!Base::Tools::isNullOrEmpty(name)) {
                    info.deps.insert(name);
                }
            }
            reader.readEndElement(fcElementObjectDeps);
        }
        std::vector<std::string> strings;
        strings.reserve(d->partialLoadObjects.size());
        for (auto& v : d->partialLoadObjects) {
            strings.emplace_back(v.first.c_str());
        }
        for (auto& name : strings) {
            loadDeps(name, d->partialLoadObjects, deps);
        }
        if (Cnt > static_cast<int>(d->partialLoadObjects.size())) {
            setStatus(Document::PartialDoc, true);
        }
        else {
            for (auto& v : d->partialLoadObjects) {
                if (!v.second) {
                    setStatus(Document::PartialDoc, true);
                    break;
                }
            }
            if (!testStatus(Document::PartialDoc)) {
                d->partialLoadObjects.clear();
            }
        }
    }

    long lastId = 0;
    for (int i = 0; i < Cnt; i++) {
        reader.readElement("Object");
        std::string type = reader.getAttribute<const char*>("type");
        std::string name = reader.getAttribute<const char*>("name");
        std::string viewType =
            reader.hasAttribute("ViewType") ? reader.getAttribute<const char*>("ViewType") : "";

        bool partial = false;
        if (!d->partialLoadObjects.empty()) {
            auto it = d->partialLoadObjects.find(name);
            if (it == d->partialLoadObjects.end()) {
                continue;
            }
            partial = !it->second;
        }

        if (!testStatus(Status::Importing) && reader.hasAttribute("id")) {
            // if not importing, then temporary reset lastObjectId and make the
            // following addObject() generate the correct id for this object.
            d->lastObjectId = reader.getAttribute<long>("id") - 1;
        }

        // To prevent duplicate name when export/import of objects from
        // external documents, we append those external object name with
        // @<document name>. Before importing (here means we are called by
        // importObjects), we shall strip the postfix. What the caller
        // (MergeDocument) sees is still the unstripped name mapped to a new
        // internal name, and the rest of the link properties will be able to
        // correctly unmap the names.
        auto pos = name.find('@');
        std::string _obj_name;
        const char* obj_name {nullptr};
        if (pos != std::string::npos) {
            _obj_name = name.substr(0, pos);
            obj_name = _obj_name.c_str();
        }
        else {
            obj_name = name.c_str();
        }

        try {
            // Use name from XML as is and do NOT remove trailing digits because
            // otherwise we may cause a dependency to itself
            // Example: Object 'Cut001' references object 'Cut' and removing the
            // digits we make an object 'Cut' referencing itself.
            DocumentObject* obj =
                addObject(type.c_str(), obj_name, /*isNew=*/false, viewType.c_str(), partial);
            if (obj) {
                if (lastId < obj->_Id) {
                    lastId = obj->_Id;
                }
                objs.push_back(obj);
                // use this name for the later access because an object with
                // the given name may already exist
                reader.addName(name.c_str(), obj->getNameInDocument());

                // restore touch/error status flags
                if (reader.hasAttribute("Touched")) {
                    if (reader.getAttribute<long>("Touched") != 0) {
                        d->touchedObjs.insert(obj);
                    }
                }
                if (reader.hasAttribute("Invalid")) {
                    obj->setStatus(ObjectStatus::Error,
                                   reader.getAttribute<bool>("Invalid"));
                    if (obj->isError() && reader.hasAttribute("Error")) {
                        d->addRecomputeLog(reader.getAttribute<const char*>("Error"), obj);
                    }
                }
                if (reader.hasAttribute("Freeze")) {
                    if (reader.getAttribute<long>("Freeze") != 0) {
                        obj->freeze();
                    }
                }
            }
        }
        catch (const Base::Exception& e) {
            Base::Console().error("Cannot create object '{}': ({})\n", name, e.what());
        }
    }
    if (!testStatus(Status::Importing)) {
        d->lastObjectId = lastId;
    }

    reader.readEndElement("Objects");
    setStatus(Document::KeepTrailingDigits, keepDigits);

    // read the features itself
    reader.clearPartialRestoreDocumentObject();
    reader.readElement("ObjectData");
    Cnt = static_cast<int>(reader.getAttribute<long>("Count"));
    for (int i = 0; i < Cnt; i++) {
        reader.readElement("Object");
        std::string name = reader.getName(reader.getAttribute<const char*>("name"));
        if (DocumentObject* pObj = getObject(name.c_str()); pObj
            && !pObj->testStatus(
                PartialObject)) {  // check if this feature has been registered
            pObj->setStatus(ObjectStatus::Restore, true);
            try {
                FC_TRACE("restoring " << pObj->getFullName());
                pObj->Restore(reader);
            }
            // Try to continue only for certain exception types if not handled
            // by the feature type. For all other exception types abort the process.
            catch (const Base::UnicodeError& e) {
                e.reportException();
            }
            catch (const Base::ValueError& e) {
                e.reportException();
            }
            catch (const Base::IndexError& e) {
                e.reportException();
            }
            catch (const Base::RuntimeError& e) {
                e.reportException();
            }
            catch (const Base::XMLAttributeError& e) {
                e.reportException();
            }

            pObj->setStatus(ObjectStatus::Restore, false);

            if (reader.testStatus(Base::XMLReader::ReaderStatus::PartialRestoreInDocumentObject)) {
                Base::Console().error("Object \"{}\" was subject to a partial restore. As a result "
                                      "geometry may have changed or be incomplete.\n",
                                      name);
                reader.clearPartialRestoreDocumentObject();
            }
        }
        reader.readEndElement("Object");
    }
    reader.readEndElement("ObjectData");

    return objs;
}

void Document::addRecomputeObject(DocumentObject* obj) // NOLINT
{
    if (testStatus(Status::Restoring) && obj) {
        setStatus(Status::RecomputeOnRestore, true);
        d->touchedObjs.insert(obj);
        obj->touch();
    }
}

std::vector<DocumentObject*> Document::importObjects(Base::XMLReader& reader)
{
    d->hashers.clear();
    if (collaborationStructuralImportDeferralRequired()
        && !d->collaborationImportDeferralActive) {
        throw Base::RuntimeError(
            "structural compatibility import requires an owned import replay scope");
    }
    Base::FlagToggler<> flag(globalIsRestoring, false);
    Base::ObjectStatusLocker<Status, Document> restoreBit(Status::Restoring, this);
    Base::ObjectStatusLocker<Status, Document> restoreBit2(Status::Importing, this);
    ExpressionParser::ExpressionImporter expImporter(reader);
    reader.readElement("Document");
    const long scheme = reader.getAttribute<long>("SchemaVersion");
    reader.DocumentSchema = static_cast<int>(scheme);
    if (reader.hasAttribute("ProgramVersion")) {
        reader.ProgramVersion = reader.getAttribute<const char*>("ProgramVersion");
    }
    else {
        reader.ProgramVersion = "pre-0.14";
    }
    if (reader.hasAttribute("FileVersion")) {
        reader.FileVersion = static_cast<int>(reader.getAttribute<unsigned long>("FileVersion"));
    }
    else {
        reader.FileVersion = 0;
    }

    // Imported objects may reference strings stored in the source document's
    // StringHasher table, for example in topological element maps. Restore the
    // source table before reading the objects so their persisted references can
    // be resolved. Use a separate hasher instead of replacing the target
    // document's table.
    if (reader.hasAttribute("StringHasher")) {
        StringHasherRef sourceHasher = new StringHasher;
        sourceHasher->Restore(reader);
        addStringHasher(sourceHasher);
    }

    std::vector<DocumentObject*> objs = readObjects(reader);
    for (const auto o : objs) {
        if (o && o->isAttachedToDocument()) {
            o->setStatus(ObjImporting, true);
            FC_LOG("importing " << o->getFullName());
            if (const auto propUUID =
                    freecad_cast<PropertyUUID*>(o->getPropertyByName("_ObjectUUID"))) {
                auto propSource =
                    freecad_cast<PropertyUUID*>(o->getPropertyByName("_SourceUUID"));
                if (!propSource) {
                    propSource = static_cast<PropertyUUID*>(
                        o->addDynamicProperty("App::PropertyUUID",
                                              "_SourceUUID",
                                              nullptr,
                                              nullptr,
                                              Prop_Output | Prop_Hidden));
                }
                if (propSource) {
                    propSource->setValue(propUUID->getValue());
                }
                propUUID->setValue(Base::Uuid::createUuid());
            }
        }
    }

    reader.readEndElement("Document");
    const bool deferImportCompletion = d->collaborationImportDeferralActive;
    if (deferImportCompletion) {
        d->collaborationActiveImportReplay->restoreImportedModelFiles();
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::ImportObjects,
            nullptr,
            nullptr,
            {},
            objs};
        notification.importReplay = d->collaborationActiveImportReplay;
        d->collaborationDeferredNotifications.push_back(std::move(notification));
    }
    else {
        signalImportObjects(objs, reader);
    }
    DocumentP::checkStringHasher(reader);
    afterRestore(objs, true);

    if (deferImportCompletion) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::FinishImportObjects,
             nullptr,
             nullptr,
             {},
             objs});
    }
    else {
        signalFinishImportObjects(objs);
    }

    for (const auto o : objs) {
        if (o && o->isAttachedToDocument()) {
            o->setStatus(ObjImporting, false);
        }
    }

    d->hashers.clear();
    return objs;
}

unsigned int Document::getMemSize() const
{
    unsigned int size = 0;

    // size of the DocObjects in the document
    for (const auto & it : d->objectArray) {
        size += it->getMemSize();
    }

    size += d->Hasher->getMemSize();

    // size of the document properties...
    size += PropertyContainer::getMemSize();

    // Undo Redo size
    size += getUndoMemSize();

    return size;
}

static std::string checkFileName(const char* file)
{
    if (!file) {
        throw Base::ValueError("A file path is required");
    }
    std::string fn(file);

    // Append extension if missing. This option is added for security reason, so
    // that the user won't accidentally overwrite other file that may be critical.
    if (GetApplication()
            .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
            ->GetBool("CheckExtension", true)) {
        constexpr std::size_t backupExtLen = sizeof(".fcbak") - 1;
        constexpr std::size_t backupAndDocExtLen = sizeof(".fcbak.fcstd") - 1;
        if (boost::iends_with(fn, ".fcbak.fcstd")) {
            fn.erase(fn.size() - backupAndDocExtLen);
            fn += ".FCStd";
            return fn;
        }
        if (boost::iends_with(fn, ".fcbak")) {
            fn.erase(fn.size() - backupExtLen);
            fn += ".FCStd";
            return fn;
        }

        const char* ext = strrchr(fn.c_str(), '.');
        if ((ext == nullptr) || !boost::iequals(ext + 1, "fcstd")) {
            if (ext && ext[1] == 0) {
                fn += "FCStd";
            }
            else {
                fn += ".FCStd";
            }
        }
    }
    return fn;
}

void Document::ensureCollaborationSaveAllowed() const
{
    // This guard deliberately runs before any save outcome construction,
    // failure-overlay update, identity staging, notification, or filesystem
    // access. A prepared transaction is rollbackable in memory; a durable
    // write of its provisional state is not.
    enforceAtomicPresentationMutationTarget(*this);
    if (d->collaborationCommitNotificationBarrier) {
        throw Base::RuntimeError(
            "document saving is unavailable during a prepared commit");
    }
}

bool Document::saveAs(const char* _file)
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this, _file] { return saveAs(_file); });
    }
    ensureCollaborationSaveAllowed();
    const std::string file = checkFileName(_file);
    return saveWithOutcomeImpl(
               DocumentSaveIntent::SaveAs, file, true, true, false)
        .succeeded();
}

DocumentSaveAsStatus Document::saveAsWithPolicy(const char* _file, const bool overwrite)
{
    ensureCollaborationSaveAllowed();
    const auto outcome = saveAsWithOutcome(_file, overwrite);
    if (outcome.succeeded()) {
        return DocumentSaveAsStatus::Saved;
    }
    return outcome.errorCode == "DESTINATION_EXISTS"
        ? DocumentSaveAsStatus::DestinationExists
        : DocumentSaveAsStatus::SaveFailed;
}

bool Document::saveCopy(const char* file) const
{
    ensureCollaborationSaveAllowed();
    return const_cast<Document*>(this)
        ->saveCopyWithOutcomeImpl(checkFileName(file), false)
        .succeeded();
}

DocumentSaveOutcome Document::saveWithOutcome()
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this] { return saveWithOutcome(); });
    }
    ensureCollaborationSaveAllowed();
    try {
        return saveWithOutcomeImpl(
            DocumentSaveIntent::Canonical, FileName.getStrValue(), false, false, true);
    }
    catch (const std::exception& exception) {
        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::Canonical;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = outcome.canonicalPath;
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = exception.what();
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    }
}

DocumentSaveOutcome Document::forceSave()
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this] { return forceSave(); });
    }
    ensureCollaborationSaveAllowed();
    try {
        return saveWithOutcomeImpl(
            DocumentSaveIntent::Force, FileName.getStrValue(), true, false, true);
    }
    catch (const std::exception& exception) {
        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::Force;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = outcome.canonicalPath;
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = exception.what();
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    }
}

DocumentSaveOutcome Document::saveAsWithOutcome(const char* file, const bool overwrite)
{
    return saveAsWithOutcome(file, overwrite, {});
}

DocumentSaveOutcome Document::saveAsWithOutcome(
    const char* file,
    const bool overwrite,
    const std::string& expectedDestinationSha256)
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([&] {
            return saveAsWithOutcome(file, overwrite, expectedDestinationSha256);
        });
    }
    ensureCollaborationSaveAllowed();
    std::string checked;
    const auto preflightFailure = [this, file](const char* message) {
        const auto previousState = getFileChangeState();
        const auto previousChanges = getPendingFileChanges();
        const bool previousFailure = d->lastCanonicalSaveFailed;
        d->lastCanonicalSaveFailed = true;
        emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure);

        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::SaveAs;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = file ? file : "";
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = message ? message : "Save As preflight failed";
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    };
    try {
        enforceAtomicPresentationMutationTarget(*this);
        checked = checkFileName(file);
    }
    catch (const Base::Exception& exception) {
        return preflightFailure(exception.what());
    }
    catch (const std::exception& exception) {
        return preflightFailure(exception.what());
    }
    catch (...) {
        return preflightFailure("Save As preflight failed with an unknown exception");
    }

    // Saving the already adopted canonical path is not a no-clobber conflict.
    // Every other overwrite=false request remains authoritative at the final
    // filesystem namespace primitive, after serialization has completed.
    const bool replaceExisting = overwrite || FileName.getStrValue() == checked;
    return saveWithOutcomeImpl(
        DocumentSaveIntent::SaveAs,
        checked,
        true,
        true,
        true,
        replaceExisting,
        expectedDestinationSha256);
}

DocumentSaveOutcome Document::saveCopyWithOutcome(const char* file)
{
    ensureCollaborationSaveAllowed();
    try {
        enforceAtomicPresentationMutationTarget(*this);
        return saveCopyWithOutcomeImpl(checkFileName(file), true);
    }
    catch (const Base::Exception& exception) {
        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::Copy;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = file ? file : "";
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = exception.what();
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    }
    catch (const std::exception& exception) {
        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::Copy;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = file ? file : "";
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = exception.what();
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    }
    catch (...) {
        DocumentSaveOutcome outcome;
        outcome.intent = DocumentSaveIntent::Copy;
        outcome.canonicalPath = FileName.getStrValue();
        outcome.targetPath = file ? file : "";
        outcome.errorCode = "SAVE_PREFLIGHT_FAILED";
        outcome.message = "Save Copy preflight failed with an unknown exception";
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return outcome;
    }
}

DocumentSaveOutcome Document::saveCopyWithOutcomeImpl(const std::string& path,
                                                      const bool captureErrors)
{
    ensureCollaborationSaveAllowed();
    const ScopedExternalChangeSave externalChangeSave(*d);
    DocumentSaveOutcome outcome;
    outcome.intent = DocumentSaveIntent::Copy;
    outcome.canonicalPath = FileName.getStrValue();
    outcome.targetPath = path;
    std::string replacementFailureCode = "FILE_WRITE_FAILED";
    std::string replacementFailureMessage = "The document copy could not be written";
    std::string committedMessage = "Saved copy to '" + path
        + "'; the original file was not changed.";

    const auto finish = [&]() {
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return std::move(outcome);
    };

    if (path.empty()) {
        outcome.errorCode = "MISSING_COPY_PATH";
        outcome.message = "A destination path is required to save a copy";
        return finish();
    }
    const auto targetIdentity = compareFilePathIdentityNoThrow(FileName.getStrValue(), path);
    if (targetIdentity == FilePathIdentity::Same) {
        outcome.errorCode = "COPY_TARGET_IS_CANONICAL";
        outcome.message = "Save Copy cannot overwrite the canonical document";
        return finish();
    }
    if (targetIdentity == FilePathIdentity::Indeterminate) {
        outcome.errorCode = "COPY_TARGET_VALIDATION_FAILED";
        outcome.message =
            "Save Copy could not verify that the destination is separate from the canonical document";
        return finish();
    }

    Internal::DocumentFileReplacementResult replacement;
    try {
        replacement = saveToFileWithPolicy(path.c_str(),
                                           nullptr,
                                           DocumentSaveIntent::Copy,
                                           true,
                                           {},
                                           FileName.getStrValue());
    }
    catch (const Base::Exception& exception) {
        if (!captureErrors) {
            outcome.errorCode = "FILE_WRITE_FAILED";
            outcome.message = exception.what();
            static_cast<void>(finish());
            throw;
        }
        outcome.errorCode = "FILE_WRITE_FAILED";
        outcome.message = exception.what();
        return finish();
    }
    catch (const std::exception& exception) {
        if (!captureErrors) {
            outcome.errorCode = "FILE_WRITE_FAILED";
            outcome.message = exception.what();
            static_cast<void>(finish());
            throw;
        }
        outcome.errorCode = "FILE_WRITE_FAILED";
        outcome.message = exception.what();
        return finish();
    }
    catch (...) {
        constexpr auto message = "The document copy failed with an unknown exception";
        if (!captureErrors) {
            outcome.errorCode = "FILE_WRITE_FAILED";
            outcome.message = message;
            static_cast<void>(finish());
            throw;
        }
        outcome.errorCode = "FILE_WRITE_FAILED";
        outcome.message = message;
        return finish();
    }

    outcome.fileWritten = replacement.fileWritten;
    outcome.durabilityVerified = replacement.durabilityVerified;
    outcome.warnings = std::move(replacement.warnings);
    if (!replacement.succeeded()) {
        if (replacement.fileWritten) {
            runPostDurableSaveMaintenance(
                outcome.warnings, "failed replacement outcome promotion", [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
                    invokePostDurableSaveCheckpoint(
                        Internal::DocumentPostDurableSaveCheckpoint::
                            BeforeFailedReplacementOutcomePromotion);
#endif
                });
        }
        if (replacement.errorCode.empty()) {
            outcome.errorCode.swap(replacementFailureCode);
        }
        else {
            outcome.errorCode.swap(replacement.errorCode);
        }
        if (replacement.message.empty()) {
            outcome.message.swap(replacementFailureMessage);
        }
        else {
            outcome.message.swap(replacement.message);
        }
        if (!captureErrors) {
            auto failure = finish();
            throw Base::FileException(failure.message.c_str(), Base::FileInfo(path.c_str()));
        }
        return finish();
    }

    outcome.disposition = DocumentSaveDisposition::CopyWritten;
    outcome.message.swap(committedMessage);
    return finish();
}
bool Document::canWriteRecoverySnapshot() const
{
    return !testStatus(Document::PartialDoc) && !testStatus(Document::TempDoc)
        && !testStatus(Document::Recomputing) && !transactionStateBlocksRecoveryWrite(*d)
        && !isPerformingTransaction() && !mustExecute()
        && d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) == 0
        && !d->pendingRemovalProcessing.load(std::memory_order_acquire)
        && d->pendingRemove.empty();
}

DocumentMutationReadiness Document::getMutationReadiness() const
{
    DocumentMutationReadiness readiness;
    const bool ownedByCurrentThread = d->documentGraphWriteOwner.load(std::memory_order_acquire)
        == std::this_thread::get_id();
    std::shared_lock<std::shared_mutex> graphReadLock(d->documentGraphMutex, std::defer_lock);
    if (!ownedByCurrentThread) {
        while (!graphReadLock.try_lock()) {
            if (d->documentGraphWritePending.load(std::memory_order_acquire) != 0) {
                readiness.commitBarrier = true;
                readiness.notificationReplay = d->collaborationReplayingNotifications.load(
                    std::memory_order_acquire
                );
                readiness.recomputing
                    = d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0;
                readiness.pendingRemoval = d->pendingRemovalProcessing.load(std::memory_order_acquire);
                readiness.ready = false;
                readiness.diagnostic = readiness.notificationReplay
                    ? "Committed notifications are being replayed"
                    : "A native commit is being prepared";
                return readiness;
            }
            std::this_thread::yield();
        }
    }
    readiness.pendingTransaction = hasPendingTransaction();
    readiness.bookedTransaction = d->bookedTransaction;
    readiness.transactionLocked = isTransactionLocked();
    readiness.recomputing = testStatus(Document::Recomputing)
        || d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0;
    readiness.pendingRemoval = d->pendingRemovalProcessing.load(std::memory_order_acquire)
        || !d->pendingRemove.empty();
    readiness.commitBarrier = d->collaborationCommitNotificationBarrier;
    readiness.notificationReplay = d->collaborationReplayingNotifications;
    readiness.poisoned = d->collaborationCommitPoisoned;
    readiness.quarantined = readiness.poisoned;
    const bool performingTransaction = isPerformingTransaction();
    const bool blockedFromGraphInspection = readiness.recomputing || readiness.commitBarrier
        || readiness.notificationReplay || performingTransaction;
    readiness.mustExecute = blockedFromGraphInspection ? false : mustExecute();
    bool writerBlocked = false;
    {
        std::lock_guard lock(d->writerGate->mutex);
        const auto owner = d->writerGate->exclusiveOwner;
        writerBlocked = owner != std::thread::id {} && owner != std::this_thread::get_id();
    }
    readiness.ready = !readiness.pendingTransaction && readiness.bookedTransaction == 0
        && !performingTransaction && !readiness.transactionLocked && !readiness.recomputing
        && !readiness.commitBarrier && !readiness.notificationReplay && !readiness.poisoned
        && !readiness.mustExecute && !readiness.pendingRemoval && !writerBlocked;

    if (readiness.poisoned) {
        readiness.diagnostic = d->collaborationCommitPoisonDiagnostic.data();
    }
    else if (readiness.commitBarrier) {
        readiness.diagnostic = "A native commit is being prepared";
    }
    else if (readiness.notificationReplay) {
        readiness.diagnostic = "Committed notifications are being replayed";
    }
    else if (readiness.pendingTransaction || readiness.bookedTransaction != 0 || performingTransaction) {
        readiness.diagnostic = "A document transaction is active";
    }
    else if (readiness.transactionLocked) {
        readiness.diagnostic = "Document transactions are locked";
    }
    else if (readiness.recomputing) {
        readiness.diagnostic = "The document is recomputing";
    }
    else if (readiness.mustExecute) {
        readiness.diagnostic = "The document has pending recompute work";
    }
    else if (readiness.pendingRemoval) {
        readiness.diagnostic = "The document has pending object removal work";
    }
    else if (writerBlocked) {
        readiness.diagnostic = "An admitted document command is executing";
    }
    else {
        readiness.diagnostic = "Ready for mutation";
    }
    // Exclusion is also a commit barrier for observers of the existing
    // readiness contract. Keep the more specific diagnostic selected above.
    readiness.commitBarrier = readiness.commitBarrier || writerBlocked;
    return readiness;
}
// Save the document under the name it has been opened
bool Document::save()
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([this] { return save(); });
    }
    ensureCollaborationSaveAllowed();

    if (testStatus(Document::PartialDoc)) {
        FC_ERR("Partial loaded document '" << Label.getValue() << "' cannot be saved");
        // TODO We don't make this a fatal error and return 'true' to make it possible to
        // save other documents that depends on this partial opened document. We need better
        // handling to avoid touching partial documents.
        return true;
    }

    if (*(FileName.getValue()) == '\0') {
        return false;
    }
    return saveWithOutcomeImpl(
               DocumentSaveIntent::Canonical,
               FileName.getStrValue(),
               false,
               false,
               false)
        .succeeded();
}

void Document::prepareCanonicalSaveMetadata()
{
    if (Tip.getValue()) {
        TipName.setValue(Tip.getValue()->getNameInDocument());
    }

    LastModifiedDate.setValue(Base::Tools::currentDateTimeString().c_str());
    const bool saveAuthor =
        GetApplication()
            .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
            ->GetBool("prefSetAuthorOnSave", false);
    if (saveAuthor) {
        LastModifiedBy.setValue(
            GetApplication()
                .GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document")
                ->GetASCII("prefAuthor", "")
                .c_str());
    }
}

DocumentSaveOutcome Document::saveWithOutcomeImpl(const DocumentSaveIntent intent,
                                                  const std::string& path,
                                                  const bool forceWrite,
                                                  const bool adoptIdentity,
                                                  const bool captureErrors,
                                                  const bool overwriteDestination,
                                                  std::string expectedDestinationSha256)
{
    ensureCollaborationSaveAllowed();
    const ScopedExternalChangeSave externalChangeSave(*d);
    DocumentSaveOutcome outcome;
    outcome.intent = intent;
    outcome.canonicalPath = FileName.getStrValue();
    outcome.targetPath = path;
    std::string replacementFailureCode = "FILE_WRITE_FAILED";
    std::string replacementFailureMessage = "The canonical file could not be written";

    const auto finish = [&]() {
        outcome.resultingState = getFileChangeState();
        outcome.pendingChanges = getPendingFileChanges();
        outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
        emitSaveOutcomeSafely(*this, outcome);
        return std::move(outcome);
    };
    const auto fail = [&](std::string code, std::string message, const bool canonicalFailure) {
        const auto previousState = getFileChangeState();
        const auto previousChanges = getPendingFileChanges();
        const bool previousFailure = d->lastCanonicalSaveFailed;
        outcome.errorCode = std::move(code);
        outcome.message = std::move(message);
        if (canonicalFailure) {
            d->lastCanonicalSaveFailed = true;
            emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure);
        }
        return finish();
    };

    // A canonical FCStd can persist PropertyXLink references into other live
    // documents. Refuse the save while any document in that exact persistent
    // dependency closure still has active or unresolved executable recompute
    // work; unrelated open documents are deliberately outside this guard.
    const auto dependencyFailure = [&]() -> std::optional<std::pair<std::string, std::string>> {
        // The dependency graph contains pointer identities. Admit published documents
        // before capturing it, and never dereference an identity that was not admitted.
        std::map<Document*, std::unique_ptr<DocumentCollaborationService::LifecyclePin>> admissions;
        for (const auto& gate : GetApplication().activeCollaborationServiceLifetimeGates()) {
            auto pin = std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
            if (auto* document = pin->document(); document && document != this) {
                admissions.emplace(document, std::move(pin));
            }
        }
        const auto dependencies = getDependentDocuments(false);
        std::erase_if(admissions, [&](const auto& admission) {
            return std::ranges::find(dependencies, admission.first) == dependencies.end();
        });
        for (auto* dependency : dependencies) {
            if (!dependency) {
                continue;
            }
            if (dependency != this && !admissions.contains(dependency)) {
                return std::pair{std::string("DEPENDENCY_UNAVAILABLE"),
                                 std::string("Canonical save refused because a dependency document is unavailable; retry")};
            }
            // Only work still in flight can leave a half-written model behind. A
            // recompute that finished and *failed* is a terminal, resolved answer:
            // the model legitimately holds an error, which is the most ordinary
            // state a FreeCAD document is ever in -- a broken constraint, an empty
            // tip shape, a feature mid-edit. Those documents have always been
            // saveable, and they must stay saveable: the coordinator keeps a failed
            // feature in its unresolved set until some later job commits it, so
            // refusing on that set made a document with an errored feature
            // impossible to save at all, and DocumentPy::saveAs() drops the result,
            // so it failed silently.
            const bool activeRecompute =
                dependency->recomputeCoordinator().hasPendingWork();
            if (activeRecompute) {
                return std::pair{
                    std::string("RECOMPUTE_PENDING"),
                    "Canonical save of document '" + std::string(getName())
                        + "' refused while dependency document '"
                        + std::string(dependency->getName())
                        + "' has pending recompute work"};
            }
        }
        return std::nullopt;
    }();
    if (dependencyFailure) {
        return fail(dependencyFailure->first, dependencyFailure->second, false);
    }

    try {
        enforceAtomicPresentationMutationTarget(*this);
    }
    catch (const Base::Exception& exception) {
        if (!captureErrors) {
            static_cast<void>(fail("SAVE_PREFLIGHT_FAILED", exception.what(), true));
            throw;
        }
        return fail("SAVE_PREFLIGHT_FAILED", exception.what(), true);
    }
    catch (const std::exception& exception) {
        if (!captureErrors) {
            static_cast<void>(fail("SAVE_PREFLIGHT_FAILED", exception.what(), true));
            throw;
        }
        return fail("SAVE_PREFLIGHT_FAILED", exception.what(), true);
    }
    catch (...) {
        constexpr auto message = "Save preflight failed with an unknown exception";
        if (!captureErrors) {
            static_cast<void>(fail("SAVE_PREFLIGHT_FAILED", message, true));
            throw;
        }
        return fail("SAVE_PREFLIGHT_FAILED", message, true);
    }

    if (testStatus(Document::PartialDoc)) {
        return fail("PARTIAL_DOCUMENT",
                    "A partially loaded document cannot be saved canonically",
                    true);
    }
    if (path.empty()) {
        return fail("MISSING_CANONICAL_PATH",
                    "The document has no canonical file path",
                    true);
    }
    // An open undo transaction is not an unstable boundary. It is how every
    // GUI command groups its edits, and the document's content is fully real
    // while one is open -- FreeCAD has always saved exactly that. Refusing
    // here made saveAs() fail for any caller that had opened a transaction,
    // and because the Python binding discards the result the file silently
    // kept its previous contents.
    //
    // The genuinely provisional state is a prepared collaboration commit, and
    // ensureCollaborationSaveAllowed() already refuses that before any of this
    // runs. What remains unsafe is writing while a transaction is actually
    // being applied or rolled back, or while a recompute is midway through
    // rewriting the objects being serialized.
    if (transacting() || testStatus(Document::Recomputing)) {
        return fail("DOCUMENT_NOT_STABLE_FOR_SAVE",
                    "The document is not at a stable save boundary",
                    true);
    }
    if (!expectedDestinationSha256.empty() && !overwriteDestination) {
        return fail("EXPECTED_DESTINATION_REQUIRES_OVERWRITE",
                    "An expected destination SHA-256 requires overwrite=true",
                    true);
    }

    const Base::FileInfo currentFile(path.c_str());
    std::string expectedDestinationSha256ForWrite = expectedDestinationSha256;
    bool protectCanonicalFile = false;
    if (intent == DocumentSaveIntent::Canonical && path == d->canonicalSavePath
        && currentFile.exists()) {
        expectedDestinationSha256ForWrite = d->canonicalFileSha256;
        protectCanonicalFile = true;
    }
    if (!forceWrite && path == d->canonicalSavePath && !bool(getPendingFileChanges())
        && currentFile.exists()) {
        const auto previousState = getFileChangeState();
        const auto previousChanges = getPendingFileChanges();
        const bool previousFailure = d->lastCanonicalSaveFailed;
        d->lastCanonicalSaveFailed = false;
        emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure);
        outcome.disposition = DocumentSaveDisposition::Unchanged;
        outcome.message = "No document changes to save. '" + path + "' was not written.";
        return finish();
    }

    const std::string oldFileName = FileName.getStrValue();
    const std::string oldLabel = Label.getStrValue();
    const std::string oldTipName = TipName.getStrValue();
    const std::string oldModifiedDate = LastModifiedDate.getStrValue();
    const std::string oldModifiedBy = LastModifiedBy.getStrValue();
    const Base::Uuid oldUid = Uid.getValue();
    const std::string oldTransientDir = TransientDir.getStrValue();
    const bool identityChanged = adoptIdentity && oldFileName != path;
    const std::string adoptedLabel = identityChanged
        ? Base::FileInfo(path.c_str()).fileNamePure()
        : oldLabel;
    const bool adoptedLabelChanged = identityChanged && oldLabel != adoptedLabel;
    std::optional<Base::FlagToggler<>> stagedNotificationSuppression;
    if (identityChanged) {
        // No provisional identity or save metadata may escape before the
        // retained-handle replacement has reached a verified durable result.
        stagedNotificationSuppression.emplace(
            d->suppressSaveBookkeepingNotifications, false);
    }

    const auto restoreBookkeeping = [&](std::string& diagnostic) noexcept {
        bool restored = true;
        const auto appendDiagnostic = [&](const char* text) noexcept {
            try {
                diagnostic += text;
            }
            catch (...) {
                // Identity verification remains authoritative even if an
                // allocation prevents a detailed diagnostic.
            }
        };
        const auto attempt = [&](const char* name, auto&& setter) {
            try {
                setter();
            }
            catch (const Base::Exception& exception) {
                restored = false;
                appendDiagnostic(name);
                appendDiagnostic(": ");
                appendDiagnostic(exception.what());
                appendDiagnostic("; ");
            }
            catch (const std::exception& exception) {
                restored = false;
                appendDiagnostic(name);
                appendDiagnostic(": ");
                appendDiagnostic(exception.what());
                appendDiagnostic("; ");
            }
            catch (...) {
                restored = false;
                appendDiagnostic(name);
                appendDiagnostic(": unknown exception; ");
            }
        };

        try {
            ScopedSaveBookkeepingProperties suppressBookkeeping(
                d->suppressSaveBookkeepingNotifications,
                d->saveBookkeepingPropertySuppression,
                d->collaborationPropertyPublicationSuppression,
                {&FileName,
                 &Label,
                 &Uid,
                 &TransientDir,
                 &TipName,
                 &LastModifiedDate,
                 &LastModifiedBy});

            // Restore identity before save metadata.  In particular Uid::onChanged
            // derives the transient-directory move from the restored FileName.
            if (identityChanged) {
                attempt("FileName", [&] { FileName.setValue(oldFileName); });
                attempt("Label", [&] { Label.setValue(oldLabel); });
                // onBeforeChange() records the staged label while the
                // notification-suppressed rollback sets the property back.
                // Restore that legacy relabel bookkeeping as well.
                attempt("Label change bookkeeping", [&] { this->oldLabel = oldLabel; });
                attempt("Uid", [&] { Uid.setValue(oldUid); });
                // Staging calls Uid.touch(), so the UUID normally never
                // changes. Touch it again after FileName restoration to run
                // Document::onChanged and move the staged transient directory
                // back to its original identity binding.
                attempt("Uid transient-directory repair", [&] { Uid.touch(); });
                // Reapply the property binding as a separate best-effort
                // repair so every setter is attempted even when an earlier
                // repair fails.
                attempt("TransientDir", [&] { TransientDir.setValue(oldTransientDir); });
            }
            attempt("TipName", [&] { TipName.setValue(oldTipName); });
            attempt("LastModifiedDate", [&] { LastModifiedDate.setValue(oldModifiedDate); });
            attempt("LastModifiedBy", [&] { LastModifiedBy.setValue(oldModifiedBy); });

            const bool identityVerified = !identityChanged
                || (FileName.getStrValue() == oldFileName && Label.getStrValue() == oldLabel
                    && Uid.getValue() == oldUid && TransientDir.getStrValue() == oldTransientDir
                    && (oldTransientDir.empty()
                        || Base::FileInfo(oldTransientDir.c_str()).exists()));
            const bool metadataVerified = TipName.getStrValue() == oldTipName
                && LastModifiedDate.getStrValue() == oldModifiedDate
                && LastModifiedBy.getStrValue() == oldModifiedBy;
            if (!identityVerified) {
                restored = false;
                appendDiagnostic("identity verification failed; ");
            }
            if (!metadataVerified) {
                restored = false;
                appendDiagnostic("save metadata verification failed; ");
            }
            outcome.canonicalPath = FileName.getStrValue();
        }
        catch (...) {
            restored = false;
            appendDiagnostic("unexpected identity rollback failure; ");
        }
        return restored;
    };

    const auto failAfterBookkeepingRestore = [&](std::string code, std::string message) {
        std::string restoreDiagnostic;
        if (!restoreBookkeeping(restoreDiagnostic)) {
            stagedNotificationSuppression.reset();
            return fail("SAVE_IDENTITY_ROLLBACK_FAILED",
                        "Save failed (" + message
                            + ") and document identity rollback could not be verified: "
                            + restoreDiagnostic,
                        true);
        }
        stagedNotificationSuppression.reset();
        return fail(std::move(code), std::move(message), true);
    };

    std::array<std::uint64_t, 6> serializedTokens = allFileChangeTokens(d->fileChangeTokens);
    Internal::DocumentFileReplacementResult replacement;
    std::string committedCanonicalPath;
    std::string committedProgramVersion;
    std::string committedMessage;
    bool tipNameChanged = false;
    bool modifiedDateChanged = false;
    bool modifiedByChanged = false;
    try {
        // Allocate every success-path string before the retained-handle commit.
        // Once that commit reports durable success, only noexcept moves/swaps
        // are permitted to establish the canonical result.
        committedCanonicalPath = path;
        committedProgramVersion = Application::Config()["BuildVersionMajor"] + "."
            + Application::Config()["BuildVersionMinor"] + "R"
            + Application::Config()["BuildRevision"];
        committedMessage = "Saved document changes to '" + path + "'.";
        if (identityChanged) {
            ScopedSaveBookkeepingProperties suppressIdentity(
                d->suppressSaveBookkeepingNotifications,
                d->saveBookkeepingPropertySuppression,
                d->collaborationPropertyPublicationSuppression,
                {&FileName, &Label, &Uid, &TransientDir});
            FileName.setValue(path);
            Label.setValue(adoptedLabel);
            Uid.touch();
            outcome.canonicalPath = path;
        }
        {
            ScopedSaveBookkeepingProperties suppressMetadata(
                d->suppressSaveBookkeepingNotifications,
                d->saveBookkeepingPropertySuppression,
                d->collaborationPropertyPublicationSuppression,
                {&TipName, &LastModifiedDate, &LastModifiedBy});
            prepareCanonicalSaveMetadata();
        }
        serializedTokens = allFileChangeTokens(d->fileChangeTokens);
        replacement = saveToFileWithPolicy(path.c_str(),
                                           &serializedTokens,
                                           intent,
                                           overwriteDestination,
                                           expectedDestinationSha256ForWrite,
                                           {});
    }
    catch (const Base::Exception& exception) {
        if (!captureErrors) {
            auto failure = failAfterBookkeepingRestore(
                "FILE_WRITE_FAILED", exception.what());
            static_cast<void>(failure);
            throw;
        }
        return failAfterBookkeepingRestore("FILE_WRITE_FAILED", exception.what());
    }
    catch (const std::exception& exception) {
        if (!captureErrors) {
            auto failure = failAfterBookkeepingRestore(
                "FILE_WRITE_FAILED", exception.what());
            static_cast<void>(failure);
            throw;
        }
        return failAfterBookkeepingRestore("FILE_WRITE_FAILED", exception.what());
    }
    catch (...) {
        constexpr auto message = "The canonical write failed with an unknown exception";
        if (!captureErrors) {
            auto failure = failAfterBookkeepingRestore("FILE_WRITE_FAILED", message);
            static_cast<void>(failure);
            throw;
        }
        return failAfterBookkeepingRestore("FILE_WRITE_FAILED", message);
    }

    outcome.fileWritten = replacement.fileWritten;
    outcome.durabilityVerified = replacement.durabilityVerified;
    outcome.warnings = std::move(replacement.warnings);
    if (!replacement.succeeded()) {
        if (!replacement.installedSha256.empty()) {
            // The bytes were installed and verified before a later failure.
            // Track them so the retry compares against the real disk content
            // instead of misreporting FreeCAD's own write as an external edit.
            const std::lock_guard lock(d->canonicalFileMetadataMutex);
            d->canonicalFileSha256 = replacement.installedSha256;
            rememberCanonicalFileMetadata(*d);
        }
        if (replacement.fileWritten) {
            runPostDurableSaveMaintenance(
                outcome.warnings, "failed replacement outcome promotion", [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
                    invokePostDurableSaveCheckpoint(
                        Internal::DocumentPostDurableSaveCheckpoint::
                            BeforeFailedReplacementOutcomePromotion);
#endif
                });
        }
        if (replacement.errorCode.empty()) {
            outcome.errorCode.swap(replacementFailureCode);
        }
        else {
            outcome.errorCode.swap(replacement.errorCode);
        }
        if (replacement.message.empty()) {
            outcome.message.swap(replacementFailureMessage);
        }
        else {
            outcome.message.swap(replacement.message);
        }
        if (protectCanonicalFile && outcome.errorCode == "DESTINATION_CHANGED") {
            outcome.message = "The file '" + path
                + "' changed on disk since it was opened or last saved. "
                  "Saving was cancelled to avoid overwriting the newer file. "
                  "Use Save As to preserve both versions or Force Save to overwrite it.";
        }
        if (!captureErrors) {
            auto failure = failAfterBookkeepingRestore(
                std::move(outcome.errorCode), std::move(outcome.message));
            throw Base::FileException(failure.message.c_str(), Base::FileInfo(path.c_str()));
        }
        return failAfterBookkeepingRestore(
            std::move(outcome.errorCode), std::move(outcome.message));
    }

    outcome.disposition = DocumentSaveDisposition::Written;
    outcome.message.swap(committedMessage);
    runPostDurableSaveMaintenance(outcome.warnings, "program-version update", [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        invokePostDurableSaveCheckpoint(
            Internal::DocumentPostDurableSaveCheckpoint::BeforeProgramVersionUpdate);
#endif
        d->programVersion.swap(committedProgramVersion);
    });
    establishCanonicalSavepoint(serializedTokens,
                                true,
                                std::move(committedCanonicalPath),
                                std::move(replacement.installedSha256));
    tipNameChanged = TipName.getStrValue() != oldTipName;
    modifiedDateChanged = LastModifiedDate.getStrValue() != oldModifiedDate;
    modifiedByChanged = LastModifiedBy.getStrValue() != oldModifiedBy;
    if (identityChanged) {
        const bool uidChanged = Uid.getValue() != oldUid;
        const bool transientDirectoryChanged =
            TransientDir.getStrValue() != oldTransientDir;
        stagedNotificationSuppression.reset();
        publishSaveAsIdentityAdoptionSafely(*this,
                                            adoptedLabelChanged,
                                            uidChanged,
                                            transientDirectoryChanged,
                                            tipNameChanged,
                                            modifiedDateChanged,
                                            modifiedByChanged);
    }
    else {
        publishCanonicalSaveMetadataSafely(
            *this, tipNameChanged, modifiedDateChanged, modifiedByChanged);
    }
    return finish();
}

bool Document::saveToFile(const char* filename) const
{
    ensureCollaborationSaveAllowed();
    return saveToFileWithPolicy(filename,
                                nullptr,
                                DocumentSaveIntent::Canonical,
                                true,
                                {},
                                {})
        .succeeded();
}

Internal::DocumentFileReplacementResult Document::saveToFileWithPolicy(
    const char* filename,
    std::array<std::uint64_t, 6>* serializedFileTokens,
    const DocumentSaveIntent intent,
    const bool overwriteDestination,
    const std::string& expectedDestinationSha256,
    const std::string& forbiddenAliasPath) const
{
    ensureCollaborationSaveAllowed();
    d->activeSaveIntents.push_back(intent);
    BOOST_SCOPE_EXIT_ALL(&) {
        d->activeSaveIntents.pop_back();
    };
    signalStartSave(*this, filename);

    // An ordinary Save does not silently replace a read-only destination. Refuse
    // before serializing anything, so the user gets the same early, typed error
    // as upstream instead of a late failure at the namespace boundary. The
    // writer's read-only override stays reachable through forceSave, which is
    // the explicit opt-in for exactly this case.
    if (intent != DocumentSaveIntent::Force) {
        Base::FileInfo destinationInfo(filename);
        if (destinationInfo.exists() && !destinationInfo.isWritable()) {
            throw Base::FileWritePermissionException(destinationInfo);
        }
    }

    auto hGrp = GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    int compression = static_cast<int>(hGrp->GetInt("CompressionLevel", 7));
    compression = std::clamp<int>(compression, Z_NO_COMPRESSION, Z_BEST_COMPRESSION);

    Internal::DocumentFileReplacementRequest request;
    request.destination = filename;
    request.mode = !expectedDestinationSha256.empty()
        ? Internal::DocumentFileReplacementMode::CompareAndSwapSha256
        : (overwriteDestination ? Internal::DocumentFileReplacementMode::Replace
                                : Internal::DocumentFileReplacementMode::NoReplace);
    request.expectedDestinationSha256 = expectedDestinationSha256;
    request.forbiddenAliasPath = forbiddenAliasPath;
    request.preserveDisplacedFile = true;
    // Only an explicit forceSave may replace a read-only destination.
    request.allowReadOnlyDestination = intent == DocumentSaveIntent::Force;

    Internal::DocumentFileWriter fileWriter(std::move(request));
    std::vector<std::unique_ptr<PreservedGuiFile>> preservedGuiFiles;
    std::vector<std::string> guiPreservationWarnings;

    // ZipWriter must finish while the retained native serialization handle is
    // still in serialization mode. DocumentFileWriter seals and verifies that
    // exact handle before performing the namespace operation.
    {
        Base::ZipWriter writer(fileWriter.serializationStream());

        writer.setComment("FreeCAD Document");
        writer.setLevel(compression);
        writer.putNextEntry("Document.xml");

        if (hGrp->GetBool("SaveBinaryBrep", false)) {
            writer.setMode("BinaryBrep");
        }

        writer.Stream() << "<?xml version='1.0' encoding='utf-8'?>" << '\n'
                        << "<!--" << '\n'
                        << " FreeCAD Document, see https://www.freecad.org for more information..."
                        << '\n'
                        << "-->" << '\n';
        if (serializedFileTokens) {
            *serializedFileTokens = allFileChangeTokens(d->fileChangeTokens);
        }
        Document::Save(writer);

        // Special handling for Gui document.
        signalSaveDocument(writer);
        // Without a GUI document subscriber (FreeCADCmd), carry the existing
        // GUI document and the files it references over unchanged.
        preserveGuiDocumentData(*this,
                                writer,
                                d->canonicalSavePath,
                                preservedGuiFiles,
                                guiPreservationWarnings);

        // write additional files
        writer.writeFiles();
        if (writer.hasErrors()) {
            // retrieve Writer error strings
            std::stringstream message;
            message << "Failed to write all data to file ";
            message << writer.getErrors().front();
            throw Base::FileException(
                message.str().c_str(), Base::FileInfo(fileWriter.temporaryPath().c_str()));
        }

        GetApplication().signalSaveDocument(*this);
    }

    auto replacement = fileWriter.commit();
    runPostDurableSaveMaintenance(replacement.warnings, "GUI preservation warning", [&] {
        replacement.warnings.insert(replacement.warnings.end(),
                                    guiPreservationWarnings.begin(),
                                    guiPreservationWarnings.end());
    });
    if (!replacement.succeeded()) {
        if (replacement.displacedFileLease) {
            // Transfer cleanup ownership before any diagnostic allocation. A
            // failed-but-written result must keep both its truthful flags and
            // its exact previous bytes even if warning construction exhausts
            // memory after the namespace operation.
            const bool retained = replacement.retainDisplacedFileForRecovery();
            runPostDurableSaveMaintenance(
                replacement.warnings, "failed replacement recovery retention", [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
                    invokePostDurableSaveCheckpoint(
                        Internal::DocumentPostDurableSaveCheckpoint::
                            BeforeFailedReplacementRecoveryWarning);
#endif
                    if (retained) {
                        replacement.warnings.push_back(
                            "The previous file was retained as recovery evidence at '"
                            + replacement.displacedFile + "'.");
                    }
                    else {
                        replacement.warnings.push_back(
                            "The previous-file recovery snapshot could not be retained after "
                            "the replacement failure.");
                    }
                });
        }
        return replacement;
    }

    bool displacedFileConsumed = false;
    if (replacement.displacedFileLease) {
        runPostDurableSaveMaintenance(replacement.warnings, "backup maintenance", [&] {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
            invokePostDurableSaveCheckpoint(
                Internal::DocumentPostDurableSaveCheckpoint::BeforeBackupMaintenance);
#endif
            // The historical BackupPolicy preference now controls only
            // retention; serialization and replacement are always atomic.
            const bool policyEnabled = hGrp->GetBool("BackupPolicy", true);
            int count_bak = static_cast<int>(GetApplication()
                                .GetParameterGroupByPath(
                                    "User parameter:BaseApp/Preferences/Document")
                                ->GetInt("CountBackupFiles", 1));
            const bool backup = GetApplication()
                                    .GetParameterGroupByPath(
                                        "User parameter:BaseApp/Preferences/Document")
                                    ->GetBool("CreateBackupFiles", true);
            if (!policyEnabled || !backup) {
                count_bak = -1;
            }
            const bool useFCBakExtension =
                GetApplication()
                    .GetParameterGroupByPath(
                        "User parameter:BaseApp/Preferences/Document")
                    ->GetBool("UseFCBakExtension", true);
            const std::string saveBackupDateFormat =
                GetApplication()
                    .GetParameterGroupByPath(
                        "User parameter:BaseApp/Preferences/Document")
                    ->GetASCII("SaveBackupDateFormat", "%Y%m%d-%H%M%S");

            BackupPolicy backupPolicy;
            if (useFCBakExtension) {
                backupPolicy.setPolicy(BackupPolicy::TimeStamp);
                backupPolicy.useBackupExtension(useFCBakExtension);
                backupPolicy.setDateFormat(saveBackupDateFormat);
            }
            else {
                backupPolicy.setPolicy(BackupPolicy::Standard);
            }
            backupPolicy.setNumberOfFiles(count_bak);
            const auto backupResult = backupPolicy.applyAfterReplacement(
                replacement.displacedFile,
                replacement.destination,
                replacement.displacedFileLease);
            replacement.warnings.insert(replacement.warnings.end(),
                                        backupResult.warnings.begin(),
                                        backupResult.warnings.end());
            displacedFileConsumed = backupResult.displacedFileConsumed;
        });

        if (!displacedFileConsumed) {
            runPostDurableSaveMaintenance(
                replacement.warnings, "backup recovery retention", [&] {
                    const std::string& recoveryPath = replacement.displacedFile;
                    if (replacement.retainDisplacedFileForRecovery()) {
                        replacement.warnings.push_back(
                            "The previous file was retained as recovery evidence at '"
                            + recoveryPath + "'.");
                    }
                    else {
                        replacement.warnings.push_back(
                            "Backup maintenance did not consume the previous-file snapshot, and "
                            "its recovery name could not be retained.");
                    }
                });
        }
    }

    // Replacement has completed. Finish observers are presentation work and
    // cannot turn an already durable file into a failed save outcome.
    //
    runPostDurableSaveMaintenance(replacement.warnings, "observer notification", [&] {
        signalFinishSave(*this, filename);
    });

    return replacement;
}

void Document::registerLabel(std::string_view newLabel)
{
    if (!newLabel.empty()) {
        d->objectLabelManager.addExactName(newLabel);
    }
}

void Document::unregisterLabel(std::string_view oldLabel)
{
    if (!oldLabel.empty()) {
        d->objectLabelManager.removeExactName(oldLabel);
    }
}

bool Document::containsLabel(std::string_view label)
{
    return d->objectLabelManager.containsName(label);
}

std::string Document::makeUniqueLabel(std::string_view modelLabel)
{
    if (modelLabel.empty()) {
        return {};
    }

    // A trailing number can be a part number rather than a generated suffix.
    // Keep the existing numbering convention when the unnumbered label exists
    // or when this label is the internal name of its object.
    if (modelLabel.back() >= '0' && modelLabel.back() <= '9') {
        const auto digits = modelLabel.find_last_not_of("0123456789");
        const auto prefix = modelLabel.substr(
            0, digits == std::string_view::npos ? 0 : digits + 1
        );
        const std::string label(modelLabel);
        const auto* object = getObject(label.c_str());
        const bool defaultLabel = object && object->Label.getStrValue() == label;
        if (!containsLabel(prefix) && !defaultLabel) {
            // Recognize a previously generated _NNN suffix when its original
            // label is still present, so copies continue the same sequence.
            auto base = modelLabel;
            if (!prefix.empty() && prefix.back() == '_'
                && containsLabel(prefix.substr(0, prefix.size() - 1))) {
                base = prefix.substr(0, prefix.size() - 1);
            }
            for (std::size_t counter = 1;; ++counter) {
                const auto digitsText = std::to_string(counter);
                std::string candidate(base);
                candidate += '_';
                if (digitsText.size() < 3) {
                    candidate.append(3 - digitsText.size(), '0');
                }
                candidate += digitsText;
                if (!containsLabel(candidate)) {
                    return candidate;
                }
            }
        }
    }
    return d->objectLabelManager.makeUniqueName(modelLabel, 3);
}

std::array<std::uint64_t, 6> Document::getPersistentFileChangeTokens() const
{
    return allFileChangeTokens(d->fileChangeTokens);
}

DocumentFileChanges Document::getPendingFileChanges() const
{
    DocumentFileChanges changes;
    if (FileName.getStrValue() != d->canonicalSavePath) {
        changes |= DocumentFileChange::Model;
    }
    if (d->fileChangeTokens.model.transactional != d->canonicalSaveTokens.model.transactional
        || d->fileChangeTokens.model.sticky != d->canonicalSaveTokens.model.sticky) {
        changes |= DocumentFileChange::Model;
    }
    if (d->fileChangeTokens.compatibility.transactional
            != d->canonicalSaveTokens.compatibility.transactional
        || d->fileChangeTokens.compatibility.sticky
            != d->canonicalSaveTokens.compatibility.sticky) {
        changes |= DocumentFileChange::Model;
    }
    if (d->fileChangeTokens.appearance.transactional
            != d->canonicalSaveTokens.appearance.transactional
        || d->fileChangeTokens.appearance.sticky
            != d->canonicalSaveTokens.appearance.sticky) {
        changes |= DocumentFileChange::Appearance;
    }
    return changes;
}

DocumentFileState Document::getFileChangeState() const
{
    if (FileName.getStrValue().empty()) {
        return DocumentFileState::NotSaved;
    }
    return getPendingFileChanges() ? DocumentFileState::Modified : DocumentFileState::Clean;
}

bool Document::hasPendingFileChanges() const
{
    return bool(getPendingFileChanges());
}

bool Document::lastCanonicalSaveFailed() const
{
    return d->lastCanonicalSaveFailed;
}

std::optional<std::pair<std::string, std::string>> Document::externalFileChange(const std::string& guiPath) const
{
    const std::lock_guard lock(d->canonicalFileMetadataMutex);
    if (d->fileSavesInProgress != 0) {
        return std::nullopt;
    }
    if (d->canonicalSavePath.empty() || d->canonicalFileSha256.empty()
        || (!guiPath.empty() && guiPath != d->canonicalSavePath)) {
        return std::pair<std::string, std::string> {};
    }
    const QFileInfo info(QString::fromUtf8(d->canonicalSavePath.c_str()));
    if (!info.exists() || !info.isFile()) {
        return std::pair<std::string, std::string> {d->canonicalSavePath, "<missing>"};
    }
    const qint64 size = info.size();
    const qint64 modifiedMs = info.lastModified().toMSecsSinceEpoch();
    if (size == d->canonicalFileSize && modifiedMs == d->canonicalFileModifiedMs) {
        return std::pair<std::string, std::string> {};
    }
    const std::string current = sha256FileForSaveGuard(d->canonicalSavePath);
    if (current.empty() || current == d->canonicalFileSha256) {
        // Metadata-only change (for example a touch): refresh the cache so
        // later polls stay cheap.
        d->canonicalFileSize = size;
        d->canonicalFileModifiedMs = modifiedMs;
        return std::pair<std::string, std::string> {};
    }
    return std::pair<std::string, std::string> {d->canonicalSavePath, current};
}

DocumentSaveIntent Document::getActiveSaveIntent() const noexcept
{
    return d->activeSaveIntents.empty() ? DocumentSaveIntent::Canonical
                                        : d->activeSaveIntents.back();
}

bool Document::shouldTrackFileChange(const Property* property) const
{
    if (!property || saveBookkeepingPropertySuppressed(*d, property)
        || d->suppressFileChangeTracking || d->rollback || d->undoing
        || testStatus(Document::Restoring) || testStatus(Document::Importing)) {
        return false;
    }
    return !property->testStatus(Property::NoModify)
        && !property->testStatus(Property::Transient)
        && !property->testStatus(Property::PropTransient)
        && !property->testStatus(Property::PropNoPersist);
}

void Document::emitFileChangeStateIfChanged(const DocumentFileState previousState,
                                            const DocumentFileChanges previousChanges,
                                            const bool previousFailure,
                                            const bool persistentMutation) noexcept
{
    try {
        if (persistentMutation || previousState != getFileChangeState()
            || !sameFileChanges(previousChanges, getPendingFileChanges())
            || previousFailure != d->lastCanonicalSaveFailed) {
            if (d->collaborationCommitNotificationBarrier) {
                const bool alreadyDeferred = std::ranges::any_of(
                    d->collaborationDeferredNotifications,
                    [](const CollaborationDeferredNotification& notification) {
                        return notification.kind
                            == CollaborationDeferredNotificationKind::FileChangeStateChanged;
                    });
                if (!alreadyDeferred) {
                    d->collaborationDeferredNotifications.push_back(
                        {CollaborationDeferredNotificationKind::FileChangeStateChanged});
                }
            }
            else {
                emitFileChangeStateSafely(*this);
            }
        }
    }
    catch (const std::exception& exception) {
        try {
            FC_ERR("File-change-state notification maintenance failed: " << exception.what());
        }
        catch (...) {
        }
    }
    catch (...) {
        try {
            FC_ERR("File-change-state notification maintenance failed with an unknown exception");
        }
        catch (...) {
        }
    }
}

void Document::markFileChange(const DocumentFileChange category,
                              const DocumentFileChangeOwnership ownership)
{
    enforceAtomicPresentationMutationTarget(*this);
    if (category == DocumentFileChange::None || d->suppressFileChangeTracking || d->rollback
        || d->undoing || testStatus(Document::Restoring) || testStatus(Document::Importing)) {
        return;
    }

    // Dirty-state bookkeeping alone is not a native model edit. Inside a
    // prepared callback it still makes the boundary observably non-empty.
    if (d->collaborationCommitNotificationBarrier) {
        Internal::PreparedLabelReferenceUpdates::noteMutation(*this);
    }
    const auto previousState = getFileChangeState();
    const auto previousChanges = getPendingFileChanges();
    const bool previousFailure = d->lastCanonicalSaveFailed;

    const bool transactional = ownership == DocumentFileChangeOwnership::AutoTransaction
        && d->activeUndoTransaction;
    if (transactional && !d->activeTransactionFileChanges) {
        d->activeTransactionFileChanges = DocumentP::TransactionFileChangeState {
            transactionalTokens(d->fileChangeTokens), transactionalTokens(d->fileChangeTokens)};
    }

    auto& channel = category == DocumentFileChange::Appearance
        ? d->fileChangeTokens.appearance
        : d->fileChangeTokens.model;
    auto& token = transactional ? channel.transactional : channel.sticky;
    token = d->nextFileChangeToken++;

    if (transactional) {
        d->activeTransactionFileChanges->after = transactionalTokens(d->fileChangeTokens);
    }
    emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure, true);
}

void Document::setCompatibilityFileModified(const bool modified,
                                            const DocumentFileChangeOwnership ownership)
{
    enforceAtomicPresentationMutationTarget(*this);
    const auto previousState = getFileChangeState();
    const auto previousChanges = getPendingFileChanges();
    const bool previousFailure = d->lastCanonicalSaveFailed;
    if (modified) {
        if (d->suppressFileChangeTracking || d->rollback || d->undoing
            || testStatus(Document::Restoring) || testStatus(Document::Importing)) {
            return;
        }
        const bool transactional = ownership == DocumentFileChangeOwnership::AutoTransaction
            && d->activeUndoTransaction;
        if (transactional && !d->activeTransactionFileChanges) {
            d->activeTransactionFileChanges = DocumentP::TransactionFileChangeState {
                transactionalTokens(d->fileChangeTokens), transactionalTokens(d->fileChangeTokens)};
        }
        auto& token = transactional ? d->fileChangeTokens.compatibility.transactional
                                    : d->fileChangeTokens.compatibility.sticky;
        token = d->nextFileChangeToken++;
        if (transactional) {
            d->activeTransactionFileChanges->after = transactionalTokens(d->fileChangeTokens);
        }
    }
    else {
        const bool transactional = ownership == DocumentFileChangeOwnership::AutoTransaction
            && d->activeUndoTransaction;
        if (transactional && !d->activeTransactionFileChanges) {
            d->activeTransactionFileChanges = DocumentP::TransactionFileChangeState {
                transactionalTokens(d->fileChangeTokens), transactionalTokens(d->fileChangeTokens)};
        }
        auto& token = transactional ? d->fileChangeTokens.compatibility.transactional
                                    : d->fileChangeTokens.compatibility.sticky;
        token = transactional ? d->canonicalSaveTokens.compatibility.transactional
                              : d->canonicalSaveTokens.compatibility.sticky;
        if (transactional) {
            d->activeTransactionFileChanges->after = transactionalTokens(d->fileChangeTokens);
        }
    }
    emitFileChangeStateIfChanged(
        previousState, previousChanges, previousFailure, modified);
}

void Document::reportRecoverySaveOutcome(const std::string& path,
                                         const bool written,
                                         const std::string& message)
{
    // Outcome-only recovery reporting is also a save intent.  Keep the
    // prepared-commit boundary side-effect free before constructing state or
    // notifying observers, matching every physical save entry point.
    ensureCollaborationSaveAllowed();
    DocumentSaveOutcome outcome;
    outcome.intent = DocumentSaveIntent::Recovery;
    outcome.canonicalPath = FileName.getStrValue();
    outcome.targetPath = path;
    outcome.disposition = written ? DocumentSaveDisposition::CopyWritten
                                  : DocumentSaveDisposition::Failed;
    outcome.fileWritten = written;
    outcome.resultingState = getFileChangeState();
    outcome.pendingChanges = getPendingFileChanges();
    outcome.lastCanonicalSaveFailed = d->lastCanonicalSaveFailed;
    outcome.errorCode = written ? std::string {} : "RECOVERY_WRITE_FAILED";
    outcome.message = !message.empty()
        ? message
        : written ? "Recovery copy updated; the original file was not changed."
                  : "Recovery copy failed; the original file was not changed.";
    emitSaveOutcomeSafely(*this, outcome);
}

void Document::restoreTransactionFileState(const int transactionId, const bool after)
{
    const auto found = d->transactionFileChanges.find(transactionId);
    if (found == d->transactionFileChanges.end()) {
        return;
    }
    const auto previousState = getFileChangeState();
    const auto previousChanges = getPendingFileChanges();
    const bool previousFailure = d->lastCanonicalSaveFailed;
    const auto restoreToken = [after](std::uint64_t& current,
                                      const std::uint64_t before,
                                      const std::uint64_t afterToken) {
        if (before == afterToken) {
            return;
        }
        const auto expected = after ? before : afterToken;
        if (current == expected) {
            current = after ? afterToken : before;
        }
        // A later non-transactional edit in the same category is intentionally
        // sticky.  Undo/redo must never erase that evidence or report a false
        // canonical match merely because an older transaction moved.
    };
    restoreToken(d->fileChangeTokens.model.transactional,
                 found->second.before.model,
                 found->second.after.model);
    restoreToken(d->fileChangeTokens.appearance.transactional,
                 found->second.before.appearance,
                 found->second.after.appearance);
    restoreToken(d->fileChangeTokens.compatibility.transactional,
                 found->second.before.compatibility,
                 found->second.after.compatibility);
    emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure, true);
}

void Document::discardTransactionFileState(const int transactionId)
{
    d->transactionFileChanges.erase(transactionId);
    d->historyGroups.erase(transactionId);
}

void Document::establishCanonicalSavepoint(const std::array<std::uint64_t, 6> tokens,
                                            const bool clearFailure,
                                            std::string canonicalPath,
                                            std::string canonicalFileSha256) noexcept
{
    const auto previousState = getFileChangeState();
    const auto previousChanges = getPendingFileChanges();
    const bool previousFailure = d->lastCanonicalSaveFailed;
    d->canonicalSaveTokens = fileChangeTokensFromArray(tokens);
    {
        const std::lock_guard lock(d->canonicalFileMetadataMutex);
        d->canonicalSavePath.swap(canonicalPath);
        d->canonicalFileSha256.swap(canonicalFileSha256);
        rememberCanonicalFileMetadata(*d);
    }
    if (clearFailure) {
        d->lastCanonicalSaveFailed = false;
    }
    emitFileChangeStateIfChanged(previousState, previousChanges, previousFailure);
}

bool Document::isAnyRestoring()
{
    return globalIsRestoring;
}

// Open the document
void Document::restore(const char* filename,
                       bool delaySignal,
                       const std::vector<std::string>& objNames)
{
    enforceAtomicPresentationMutationTarget(*this);
    std::optional<XLinkObjectTransition> xlinkClear(std::in_place, *this);
    const bool previousFileChangeSuppression = d->suppressFileChangeTracking;
    d->suppressFileChangeTracking = true;
    BOOST_SCOPE_EXIT_ALL(&) {
        d->suppressFileChangeTracking = previousFileChangeSuppression;
    };
    clearUndos();
    d->activeObject = nullptr;
    const auto clearPublication = documentClearPublicationRequests(*this, d->objectArray);

    bool signal = false;
    Document* activeDoc = GetApplication().getActiveDocument();
    if (!d->objectArray.empty()) {
        signal = true;
        GetApplication().notifyDocumentPreDelete(*this);
        clearObjectDependenciesForDocumentTeardown();
        d->clearDocument();
    }

    Base::FlagToggler<> flag(globalIsRestoring, false);

    setStatus(Document::PartialDoc, false);

    d->clearRecomputeLog();
    d->objectLabelManager.clear();
    d->objectArray.clear();
    d->objectNameManager.clear();
    d->objectMap.clear();
    d->objectIdMap.clear();
    d->lastObjectId = 0;

    if (!clearPublication.empty() && !collaborationRevisionPublicationSuppressed()) {
        static_cast<void>(d->collaborationRevisions.publish(clearPublication));
    }
    d->collaborationObjectIdentities.clear();
    xlinkClear.reset();

    if (signal) {
        GetApplication().signalNewDocument(*this, true);
        if (activeDoc == this) {
            GetApplication().setActiveDocument(this);
        }
    }

    if (!filename) {
        filename = FileName.getValue();
    }
    Base::FileInfo fi(filename);
    Base::ifstream file(fi, std::ios::in | std::ios::binary);
    std::streambuf* buf = file.rdbuf();
    std::streamoff size = buf->pubseekoff(0, std::ios::end, std::ios::in);
    buf->pubseekoff(0, std::ios::beg, std::ios::in);
    if (size < 22) {  // an empty zip archive has 22 bytes
        throw Base::FileException("Invalid project file", filename);
    }

    zipios::ZipInputStream zipstream(file);
    Base::XMLReader reader(filename, zipstream);

    if (!reader.isValid()) {
        throw Base::FileException("Error reading compression file", filename);
    }

    GetApplication().signalStartRestoreDocument(*this);
    setStatus(Document::Restoring, true);

    d->partialLoadObjects.clear();
    for (auto& name : objNames) {
        d->partialLoadObjects.emplace(name, true);
    }
    try {
        Document::Restore(reader);
    }
    catch (const Base::Exception& e) {
        Base::Console().error("Invalid Document.xml: {}\n", e.what());
        setStatus(Document::RestoreError, true);
    }

    d->partialLoadObjects.clear();
    d->programVersion = reader.ProgramVersion;

    // Special handling for Gui document, the view representations must already
    // exist, what is done in Restore().
    // Note: This file doesn't need to be available if the document has been created
    // without GUI. But if available then follow after all data files of the App document.
    signalRestoreDocument(reader);
    reader.readFiles(zipstream);

    DocumentP::checkStringHasher(reader);

    if (reader.testStatus(Base::XMLReader::ReaderStatus::PartialRestore)) {
        setStatus(Document::PartialRestore, true);
        Base::Console().error("There were errors while loading the file. Some data might have been "
                              "modified or not recovered at all. Look above for more specific "
                              "information about the objects involved.\n");
    }

    if (!delaySignal) {
        // afterRestore establishes the canonical baseline and may deliberately
        // mark migrated link stamps dirty, so it must run with the caller's
        // tracking policy rather than the restore bookkeeping suppression.
        d->suppressFileChangeTracking = previousFileChangeSuppression;
        afterRestore(true);
        d->suppressFileChangeTracking = true;
    }
}

bool Document::afterRestore(const bool checkPartial)
{
    Base::FlagToggler<> flag(globalIsRestoring, false);
    if (!afterRestore(d->objectArray, checkPartial)) {
        FC_WARN("Reload partial document " << getName());
        GetApplication().signalPendingReloadDocument(*this);
        return false;
    }
    const std::string restoredCanonicalPath = FileName.getStrValue();
    const std::string restoredFileSha256 = sha256FileForSaveGuard(restoredCanonicalPath);
    GetApplication().signalFinishRestoreDocument(*this);
    setStatus(Document::Restoring, false);
    establishCanonicalSavepoint(allFileChangeTokens(d->fileChangeTokens),
                                true,
                                restoredCanonicalPath,
                                restoredFileSha256);
    if (FileName.getStrValue() != restoredCanonicalPath) {
        // A finish-restore observer may deliberately redirect FileName.  The
        // restored archive remains the canonical baseline, so publish the
        // resulting path mismatch even though the observer ran while the
        // Restoring guard suppressed ordinary mutation tracking.
        emitFileChangeStateIfChanged(getFileChangeState(),
                                     getPendingFileChanges(),
                                     d->lastCanonicalSaveFailed,
                                     true);
    }
    if (testStatus(Document::LinkStampChanged)) {
        markFileChange(DocumentFileChange::Model);
    }
    return true;
}

bool Document::afterRestore(const std::vector<DocumentObject*>& objArray, bool checkPartial)
{
    checkPartial = checkPartial && testStatus(Document::PartialDoc);
    if (checkPartial && !d->touchedObjs.empty()) {
        return false;
    }

    // Some link type properties cannot restore link information until other
    // objects have been restored. For example, PropertyExpressionEngine and
    // PropertySheet with expressions containing a label reference. So we add
    // the Property::afterRestore() interface to let them sort it out. Note,
    // this API is not called in object dependency order, because the order
    // information is not ready yet.
    std::map<DocumentObject*, std::vector<Property*>> propMap;
    for (auto obj : objArray) {
        auto& props = propMap[obj];
        obj->getPropertyList(props);
        for (auto prop : props) {
            try {
                prop->afterRestore();
            }
            catch (const Base::Exception& e) {
                FC_ERR("Failed to restore " << obj->getFullName() << '.' << prop->getName() << ": "
                                            << e.what());
            }
        }
    }

    if (checkPartial && !d->touchedObjs.empty()) {
        // partial document touched, signal full reload
        return false;
    }

    std::set<DocumentObject*> objSet(objArray.begin(), objArray.end());
    auto objs = getDependencyList(objArray.empty() ? d->objectArray : objArray, DepSort);
    for (auto obj : objs) {
        if (objSet.find(obj) == objSet.end()) {
            continue;
        }
        try {
            for (auto prop : propMap[obj]) {
                prop->onContainerRestored();
            }
            bool touched = false;
            auto returnCode =
                obj->ExpressionEngine.execute(PropertyExpressionEngine::ExecuteOnRestore, &touched);
            if (returnCode != DocumentObject::StdReturn) {
                FC_ERR("Expression engine failed to restore " << obj->getFullName() << ": "
                                                              << returnCode->Why);
                d->addRecomputeLog(returnCode);
            }
            obj->onDocumentRestored();
            if (touched) {
                d->touchedObjs.insert(obj);
            }
        }
        catch (const Base::Exception& e) {
            d->addRecomputeLog(e.what(), obj);
            FC_ERR("Failed to restore " << obj->getFullName() << ": " << e.what());
        }
        catch (std::exception& e) {
            d->addRecomputeLog(e.what(), obj);
            FC_ERR("Failed to restore " << obj->getFullName() << ": " << e.what());
        }
        catch (...) {

            // If a Python exception occurred, it must be cleared immediately.
            // Otherwise, the interpreter remains in a dirty state, causing
            // Segfaults later when FreeCAD interacts with Python.
            if (PyErr_Occurred()) {
                Base::Console().error("Python error during object restore:\n");
                PyErr_Print(); // Print the traceback to stderr/Console
                PyErr_Clear(); // Reset the interpreter state
            }

            d->addRecomputeLog("Unknown exception on restore", obj);
            FC_ERR("Failed to restore " << obj->getFullName() << ": " << "unknown exception");
        }
        if (obj->isValid()) {
            auto& props = propMap[obj];
            props.clear();
            // refresh properties in case the object changes its property list
            obj->getPropertyList(props);
            for (auto prop : props) {
                auto link = freecad_cast<PropertyLinkBase*>(prop);
                int res {0};
                std::string errMsg;
                if (link && ((res = link->checkRestore(&errMsg)) != 0)) {
                    d->touchedObjs.insert(obj);
                    if (res == 1 || checkPartial) {
                        FC_WARN(obj->getFullName() << '.' << prop->getName() << ": " << errMsg);
                        setStatus(Document::LinkStampChanged, true);
                        if (checkPartial) {
                            return false;
                        }
                    }
                    else {
                        FC_ERR(obj->getFullName() << '.' << prop->getName() << ": " << errMsg);
                        d->addRecomputeLog(errMsg, obj);
                        setStatus(Document::PartialRestore, true);
                    }
                }
            }
        }

        if (checkPartial && !d->touchedObjs.empty()) {
            // partial document touched, signal full reload
            return false;
        }
        if (!d->touchedObjs.contains(obj)) {
            obj->purgeTouched();
        }

        if (d->collaborationImportDeferralActive) {
            d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::FinishRestoreObject, obj});
        }
        else {
            signalFinishRestoreObject(*obj);
        }
    }

    d->touchedObjs.clear();
    return true;
}

bool Document::isSaved() const
{
    const std::string name = FileName.getValue();
    return !name.empty();
}

/** Label is the visible name of a document shown e.g. in the windows title
 * or in the tree view. The label almost (but not always e.g. if you manually change it)
 * matches with the file name where the document is stored to.
 * In contrast to Label the method getName() returns the internal name of the document that only
 * matches with Label when loading or creating a document because then both are set to the same
 * value. Since the internal name cannot be changed during runtime it must differ from the Label
 * after saving the document the first time or saving it under a new file name.
 * @ note More than one document can have the same label name.
 * @ note The internal is always guaranteed to be unique because @ref Application::newDocument()
 * checks for a document with the same name and makes it unique if needed. Hence you cannot rely on
 * that the internal name matches with the name you passed to Application::newDoument(). You should
 * use the method getName() instead.
 */
const char* Document::getName() const
{
    // return GetApplication().getDocumentName(this);
    return myName.c_str();
}

std::string Document::getFullName() const
{
    return myName;
}

void Document::setAutoCreated(bool value) {
    autoCreated = value;
}

bool Document::isAutoCreated() const {
    return autoCreated;
}

bool Document::isReadOnlyFile() const {
    std::string filename = FileName.getValue();
    Base::FileInfo documentFileInfo(filename);
    return documentFileInfo.exists() && !documentFileInfo.isWritable();
}

const char* Document::getProgramVersion() const
{
    return d->programVersion.c_str();
}

const char* Document::getFileName() const
{
    return testStatus(TempDoc) ? TransientDir.getValue() : FileName.getValue();
}

std::string Document::getFileNameSnapshot() const
{
    return d->fileNameState->snapshot();
}

void Document::storeDocumentStringProperty(const PropertyString& property,
                                           std::string& value,
                                           std::string& replacement)
{
    auto snapshot = replacement;
    auto& state = *d->fileNameState;
    {
        std::lock_guard lock(state.mutex);
        value.swap(replacement);
        if (&property == &Label) {
            state.documentLabel.swap(snapshot);
        }
        else if (&property == &FileName) {
            state.fileName.swap(snapshot);
        }
        else {
            state.transientDir.swap(snapshot);
        }
    }
    if (&property == &FileName) {
        GetApplication().invalidateDocumentPathCache();
    }
}

bool Document::parkTransactionForNestedCommit()
{
    if (d->nestedCommitParked) {
        return false;
    }
    // openTransaction() books a name and defers creating the transaction until
    // the first change, so a caller inside one may have a booking, a live
    // transaction, or both. Set aside whichever exists: the booking so the
    // commit's own transaction cannot consume or clear it, and the live
    // transaction so its records survive to be folded back into.
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        if (!d->activeUndoTransaction && d->bookedTransaction == 0) {
            return false;
        }
        d->parkedNestedTransaction = d->activeUndoTransaction;
        d->activeUndoTransaction = nullptr;
        d->parkedNestedBookedTransaction = d->bookedTransaction;
        d->bookedTransaction = 0;
    }
    // The nested commit's own _openTransaction() unconditionally resets
    // activeTransactionFileChanges, so the caller's before/after snapshot has
    // to be parked here or it is lost before the nested commit even runs. A
    // caller that has not made a transactional file change yet has no
    // snapshot to park, so synthesize a no-op one from the current tokens.
    d->parkedNestedTransactionFileChanges = d->activeTransactionFileChanges
        ? *d->activeTransactionFileChanges
        : DocumentP::TransactionFileChangeState {
              transactionalTokens(d->fileChangeTokens),
              transactionalTokens(d->fileChangeTokens)};
    d->activeTransactionFileChanges.reset();
    d->nestedCommitParked = true;
    return true;
}

void Document::restoreParkedTransactionAfterNestedCommit() noexcept
{
    if (!d->nestedCommitParked) {
        return;
    }
    d->nestedCommitParked = false;  // no re-entry into the fold below
    Transaction* stray = nullptr;
    {
        std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
        stray = d->activeUndoTransaction;
        d->activeUndoTransaction = d->parkedNestedTransaction;
        d->parkedNestedTransaction = nullptr;
        d->bookedTransaction = d->parkedNestedBookedTransaction;
        d->parkedNestedBookedTransaction = 0;
    }

    if (stray) {
        // The commit's transaction is still open, so it neither folded nor
        // rolled back. Fold it now rather than strand the caller's or leak it.
        if (d->activeUndoTransaction) {
            retargetCollaborationTransactionNotifications(stray, d->activeUndoTransaction);
            stray->mergeInto(*d->activeUndoTransaction);
            {
                std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                mUndoMap.erase(stray->getID());
            }
            discardTransactionFileState(stray->getID());
            delete stray;
        }
        else if (stray->getID() == d->bookedTransaction || stray->isEmpty()) {
            // openCollaborationCommitTransaction() minted this under the
            // caller's booked id (the ordinary booking-only case), or it
            // recorded nothing at all. Either way it can become the
            // caller's transaction without breaking the invariant that
            // activeUndoTransaction->getID() == bookedTransaction.
            std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
            d->activeUndoTransaction = stray;
        }
        else {
            // Opened during the park by something other than
            // openCollaborationCommitTransaction() (reachable: notification
            // replay hits _checkTransaction(), which falls back to
            // GetApplication().getGlobalTransaction() because the booking is
            // parked), so it carries an id the caller's booking does not
            // name. Adopting it would break the booked-id invariant; retire
            // it as its own step rather than strand its records.
            FC_WARN("nested commit left a transaction with an unbookable id");
            const int booked = d->bookedTransaction;
            {
                std::lock_guard<std::mutex> historyLock(d->transactionHistoryMutex);
                d->activeUndoTransaction = stray;
            }
            _commitTransaction(false);  // parked flag already cleared
            d->bookedTransaction = booked;  // _commitTransaction zeroes it
        }
    }

    if (d->parkedNestedTransactionFileChanges) {
        if (d->activeUndoTransaction) {
            auto restored = *d->parkedNestedTransactionFileChanges;
            // The nested commit's own file changes belong to the caller's step,
            // so fold them into the restored record's 'after' rather than the
            // nested commit's now-discarded one; otherwise undo/abort would
            // restore the file-change tokens to a state that predates the
            // recompute, leaving the document reported dirty after a rollback
            // that already restored its content.
            restored.after = transactionalTokens(d->fileChangeTokens);
            d->activeTransactionFileChanges = restored;
        }
        // Otherwise no transaction owns this snapshot. Every consumer
        // (_commitTransaction, _abortTransaction,
        // rollbackCollaborationTransaction) is gated on activeUndoTransaction,
        // so installing it only leaves state nothing can retire.
        d->parkedNestedTransactionFileChanges.reset();
    }
}

bool Document::hasParkedNestedTransaction() const noexcept
{
    return d->nestedCommitParked;
}

void Document::discardCollaborationNotificationsForDestroyedObject(
    const DocumentObject* object) noexcept
{
    if (!object || !d->collaborationCommitNotificationBarrier) {
        return;
    }
    try {
        auto& notifications = d->collaborationDeferredNotifications;
        for (auto& notification : notifications) {
            auto& objects = notification.objects;
            objects.erase(std::remove(objects.begin(), objects.end(), object),
                          objects.end());
        }
        // A record naming this object cannot be replayed once it is gone: the
        // deletion notification alone reads and writes the object's name
        // pointer. Its properties die with it, so records naming those go too.
        notifications.erase(
            std::remove_if(
                notifications.begin(),
                notifications.end(),
                [object](const CollaborationDeferredNotification& notification) {
                    return notification.object == object
                        || notification.propertyContainer
                            == static_cast<const PropertyContainer*>(object);
                }),
            notifications.end());
    }
    catch (...) {
        // Nothing here may throw out of a destructor.
    }
}

void Document::retargetCollaborationTransactionNotifications(
    const Transaction* retiring,
    Transaction* replacement) noexcept
{
    if (!retiring || retiring == replacement) {
        return;
    }
    auto& notifications = d->collaborationDeferredNotifications;
    for (auto entry = notifications.begin(); entry != notifications.end();) {
        const bool namesRetiring =
            (entry->kind == CollaborationDeferredNotificationKind::TransactionAppendObject
             || entry->kind == CollaborationDeferredNotificationKind::TransactionRemoveObject)
            && entry->transaction == retiring;
        if (!namesRetiring) {
            ++entry;
            continue;
        }
        if (!replacement
            && entry->kind
                == CollaborationDeferredNotificationKind::TransactionAppendObject) {
            // Nothing survives to append the view provider to.
            entry = notifications.erase(entry);
            continue;
        }
        entry->transaction = replacement;
        ++entry;
    }
}

/// Remove all modifications. After this call The document becomes valid again.
void Document::purgeTouched() // NOLINT
{
    for (const auto It : d->objectArray) {
        It->purgeTouched();
    }
}

void Document::settleRecomputedFeature(DocumentObject& object)
{
    // The legacy recompute loop did this inline, right where it settled each
    // object: purge the object's own touch state, and mark everything that
    // depends on it so a later recompute knows it is stale. Recompute now
    // settles a feature inside its own committed operation, one feature at a
    // time, so the propagation has no loop to live in and has to travel with
    // the settling itself. Without it a partial recompute -- recompute([obj]),
    // which is exactly what the coordinator issues -- silently leaves every
    // dependent reporting Up-to-date while holding a stale value.
    //
    const bool fineGrained = GetApplication().isFineGrainedRecomputeEnabled();
    struct CapturedBacklink
    {
        std::weak_ptr<Internal::RecomputeBacklinkTarget> token;
        std::weak_ptr<Internal::CollaborationServiceLifetimeGate> lifetimeGate;
        DocumentInstanceId documentInstanceId;
        long objectId;
        std::uint64_t attachmentId;
        std::string property;
    };
    std::vector<CapturedBacklink> local;
    std::vector<CapturedBacklink> foreign;
    std::vector<CollaborationDeferredExternalRecompute> immediate;
    auto& external = d->collaborationCommitNotificationBarrier
        ? d->collaborationDeferredExternalRecomputes
        : immediate;
    if (!fineGrained) {
        object.purgeTouched();
    }
    const auto sourceIdentity = GetApplication().collaborationRegistry().identity(*this);
    const std::weak_ptr<Internal::CollaborationServiceLifetimeGate> sourceLifetimeGate =
        collaborationService().lifetimeGate();
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        const auto capture = [&](const auto& weak, const std::string& property) {
            const auto token = weak.lock();
            if (!token || !token->attached || !token->ownerDocument || !token->object) {
                return;
            }
            CapturedBacklink captured {weak, token->lifetimeGate, token->documentInstanceId,
                                       token->objectId, token->attachmentId, property};
            if (token->ownerDocument == this) {
                local.push_back(std::move(captured));
                return;
            }
            foreign.push_back(std::move(captured));
        };

        if (fineGrained) {
            // touchedProps must be read before purgeTouched clears it.
            for (std::size_t i = 0; i < object._recomputeBacklinkTarget->inListProp.size(); ++i) {
                if (i >= object._recomputeBacklinkTarget->recomputePropertyBacklinks.size()) {
                    break;
                }
                const auto& edge = object._recomputeBacklinkTarget->inListProp[i];
                if (edge.toProp.empty() || object.touchedProps.contains(edge.toProp)) {
                    capture(object._recomputeBacklinkTarget->recomputePropertyBacklinks[i].dependent,
                            edge.fromProp);
                }
            }
        }
        else {
            for (const auto& backlink : object._recomputeBacklinkTarget->recomputeBacklinks) {
                capture(backlink.dependent, {});
            }
        }
    }
    for (const auto& captured : foreign) {
        if (!sourceIdentity || !captured.documentInstanceId) {
            continue;
        }
        const auto identity = GetApplication().collaborationRegistry().identity(
            captured.documentInstanceId);
        if (!identity || identity->state != DocumentLifecycleState::Live) {
            continue;
        }
        auto record = std::ranges::find_if(external, [&](const auto& candidate) {
            return candidate.document == *identity && candidate.attachmentId == captured.attachmentId;
        });
        if (record == external.end()) {
            record = external.emplace(external.end(), CollaborationDeferredExternalRecompute {
                *identity, captured.lifetimeGate, captured.token, captured.objectId,
                captured.attachmentId, {}, *sourceIdentity, sourceLifetimeGate});
        }
        if (fineGrained && std::ranges::find(record->propertyNames, captured.property)
                == record->propertyNames.end()) {
            record->propertyNames.push_back(captured.property);
        }
    }
    for (const auto& captured : local) {
        DocumentObject* dependent = nullptr;
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            const auto token = captured.token.lock();
            if (token && token->attached && token->ownerDocument == this
                && token->attachmentId == captured.attachmentId) {
                dependent = token->object;
            }
        }
        // Earlier callbacks may remove or reattach a later captured dependent.
        // The serialized owner boundary protects membership through this use.
        if (dependent && getObjectByID(captured.objectId) == dependent) {
            if (fineGrained) {
                dependent->enforceRecompute(captured.property);
            }
            else {
                dependent->enforceRecompute();
            }
        }
    }
    if (fineGrained) {
        object.purgeTouched();
    }
    for (const auto& record : immediate) {
        enqueueDeferredExternalRecompute(record);
    }
}

bool Document::isTouched() const
{
    for (const auto It : d->objectArray) {
        if (It->isTouched()) {
            return true;
        }
    }
    return false;
}

vector<DocumentObject*> Document::getTouched() const
{
    vector<DocumentObject*> result;

    for (auto It : d->objectArray) {
        if (It->isTouched()) {
            result.push_back(It);
        }
    }

    return result;
}

void Document::setClosable(bool c) // NOLINT
{
    setStatus(Document::Closable, c);
}

bool Document::isClosable() const
{
    return testStatus(Document::Closable);
}

bool Document::isCloseExcluded() const noexcept
{
    return d->closeExclusionDepth.load(std::memory_order_acquire) != 0;
}

int Document::countObjects() const
{
    return static_cast<int>(d->objectArray.size());
}

void Document::getLinksTo(std::set<DocumentObject*>& links,
                          const DocumentObject* obj,
                          const int options,
                          const int maxCount,
                          const std::vector<DocumentObject*>& objs) const
{
    collectLinksTo(links, obj, options, maxCount, objs.empty() ? d->objectArray : objs, {});
}

void Document::LinkSearchReads::capture(
    const DocumentObject* object, const Internal::RecomputeObjectAttachment& attachment)
{
    captured.try_emplace(object, attachment);
}

bool Document::LinkSearchReads::admit(const DocumentObject* object)
{
    if (admitted.contains(object)) {
        return true;
    }
    const auto snapshot = captured.find(object);
    auto read = snapshot == captured.end()
        ? Document::readAttachedObject(object)
        : Document::readAttachedObject(snapshot->second, object);
    if (!read) {
        return false;
    }
    admitted.emplace(object, std::move(read));
    return true;
}

void Document::LinkSearchReads::retainResults(
    const DocumentObject* queried, const std::set<DocumentObject*>& results)
{
    std::erase_if(admitted, [&](const auto& entry) {
        return entry.first != queried && !results.contains(entry.second->object());
    });
}

void Document::visitLinksTo(
    const DocumentObject* object, int options, int maxCount,
    const std::function<void(const std::set<DocumentObject*>&)>& visitor) const
{
    std::set<DocumentObject*> links;
    auto& document = *const_cast<Document*>(this);
    auto pin = propertyLinkPinLifetimeGate(propertyLinkLifetimeGate(document.collaborationService()).lock());
    if (!pin) {
        throw Base::RuntimeError("Link search document is closing");
    }
    LinkSearchReads reads;
    const auto admit = [&](const DocumentObject* candidate) { return reads.admit(candidate); };
    if (object && !admit(object)) {
        visitor(links);
        return;
    }
    {
        ModelReadScope read(document, "Link search document is busy. Retry when its edit finishes.");
        std::vector<DocumentObject*> candidates;
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            candidates.reserve(d->objectArray.size());
            for (auto* candidate : d->objectArray) {
                const auto& token = candidate->_recomputeBacklinkTarget;
                if (!token->attached || token->ownerDocument != this) {
                    continue;
                }
                candidates.push_back(candidate);
                reads.capture(candidate, {token, token->lifetimeGate, this, token->attachmentId});
            }
        }
        collectLinksTo(links, object, options, maxCount, candidates, admit);
    }
    visitor(links);
}

void Document::collectLinksTo(
    std::set<DocumentObject*>& links, const DocumentObject* obj, const int options,
    const int maxCount, const std::vector<DocumentObject*>& candidates,
    const std::function<bool(const DocumentObject*)>& admit) const
{
    std::map<const DocumentObject*, std::vector<DocumentObject*>> linkMap;
    for (auto o : candidates) {
        if (o == obj || (admit && !admit(o))) {
            continue;
        }
        auto linked = o;
        if ((options & GetLinkArrayElement) != 0) {
            linked = o->getLinkedObject(false);
        }
        else {
            const auto ext = o->getExtensionByType<LinkBaseExtension>(true);
            linked =
                ext ? ext->getTrueLinkedObject(false, nullptr, 0, true, admit)
                    : o->getLinkedObject(false);
        }

        if (linked && linked != o && (!admit || admit(linked))) {
            if ((options & GetLinkRecursive) != 0) {
                linkMap[linked].push_back(o);
            }
            else if (linked == obj || !obj) {
                if (((options & GetLinkExternal) != 0) && linked->getDocument() == o->getDocument()) {
                    continue;
                }
                if ((options & GetLinkedObject) != 0) {
                    links.insert(linked);
                }
                else {
                    links.insert(o);
                }
                if ((maxCount != 0) && maxCount <= static_cast<int>(links.size())) {
                    return;
                }
            }
        }
    }

    if ((options & GetLinkRecursive) == 0) {
        return;
    }

    std::vector<const DocumentObject*> current(1, obj);
    // Only newly discovered links enter the next pass, even in a cycle.
    while (!current.empty()) {
        std::vector<const DocumentObject*> next;
        for (const DocumentObject* o : current) {
            auto iter = linkMap.find(o);
            if (iter == linkMap.end()) {
                continue;
            }
            for (DocumentObject* link : iter->second) {
                if (links.insert(link).second) {
                    if ((maxCount != 0) && maxCount <= static_cast<int>(links.size())) {
                        return;
                    }
                    next.push_back(link);
                }
            }
        }
        current = std::move(next);
    }
}

bool Document::hasLinksTo(const DocumentObject* obj) const
{
    std::set<DocumentObject*> links;
    getLinksTo(links, obj, 0, 1);
    return !links.empty();
}

std::vector<DocumentObject*> Document::getInList(const DocumentObject* me) const
{
    // result list
    std::vector<DocumentObject*> result;
    // go through all objects
    for (const auto& [name, object] : d->objectMap) {
        // get the outList and search if me is in that list
        std::vector<DocumentObject*> OutList = object->getOutList();
        for (const auto obj : OutList) {
            if (obj && obj == me) {
                // add the parent object
                result.push_back(object);
            }
        }
    }
    return result;
}

// A recompute plan traverses foreign objects to preserve dependency ordering,
// but it only schedules local objects. Retain the foreign admissions until
// the graph is sorted, then release them before submitting any work.
class Document::RecomputeDependencyRead
{
public:
    class Unavailable : public Base::RuntimeError
    {
    public:
        using Base::RuntimeError::RuntimeError;
    };

private:
    struct ForeignDocument
    {
        std::shared_ptr<DocumentCollaborationService::LifecyclePin> pin;
        Document* document;
        std::unique_lock<std::recursive_mutex> commitLock;

        explicit ForeignDocument(const Internal::RecomputeObjectAttachment& attachment)
            : pin(std::make_shared<DocumentCollaborationService::LifecyclePin>(
                  attachment.lifetimeGate.lock(), std::optional{attachment.ownerDocument}))
            , document(pin->document())
        {
            if (!document) {
                throw Unavailable("Dependency document is closing");
            }
            commitLock = document->tryAcquireRecomputeSourceLock();
            if (!commitLock.owns_lock() || document->collaborationNestedRecomputeCaptureBlocked()) {
                throw Unavailable("Dependency document is busy. Retry recompute after it finishes.");
            }
            document->beginCollaborationStableReadCapture();
        }

        ~ForeignDocument()
        {
            document->finishCollaborationStableReadCapture();
        }
    };

public:
    explicit RecomputeDependencyRead(const Document& owner)
        : owner(owner)
    {}

    bool admit(const DocumentObject* object)
    {
        if (foreignObjects.contains(object)) {
            return true;
        }
        const auto attachment = Internal::recomputeObjectAttachment(object);
        if (!attachment) {
            return false;
        }
        if (attachment->ownerDocument == &owner) {
            return true;
        }
        auto& admitted =
            foreignDocuments.try_emplace(attachment->ownerDocument, *attachment).first->second;
        std::unique_ptr<XLinkObjectRead> read;
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            auto target = Internal::resolveRecomputeAttachmentLocked(*attachment, *admitted.document,
                                                                     object);
            if (!Internal::isReadableXLinkAttachmentLocked(target.get())
                || admitted.document->d->clearingXLinkObjects) {
                return false;
            }
            read = std::make_unique<XLinkObjectRead>(*admitted.document, admitted.pin,
                                                     std::move(target));
        }
        foreignObjects.emplace(object, std::move(read));
        return true;
    }

private:
    const Document& owner;
    std::unordered_map<const Document*, ForeignDocument> foreignDocuments;
    std::unordered_map<const DocumentObject*, std::unique_ptr<XLinkObjectRead>> foreignObjects;
};

// This function unifies the old _rebuildDependencyList() and
// getDependencyList().  The algorithm basically obtains the object dependency
// by recrusivly visiting the OutList of each object in the given object array.
// It makes sure to call getOutList() of each object once and only once, which
// makes it much more efficient than calling getRecursiveOutList() on each
// individual object.
//
// The problem with the original algorithm is that, it assumes the objects
// inside any OutList are all within the given object array, so it does not
// recursively call getOutList() on those dependent objects inside. This
// assumption is broken by the introduction of PropertyXLink which can link to
// external object.
//
static void buildDependencyList(const std::vector<DocumentObject*>& objectArray,
                                const int options,
                                 std::vector<DocumentObject*>* depObjs,
                                 DependencyList* depList,
                                 std::map<DocumentObject*, Vertex>* objectMap,
                                 bool* touchCheck = nullptr,
                                 const std::function<bool(const DocumentObject*)>& admit = {})
{
    std::map<DocumentObject*, std::vector<DocumentObject*>> outLists;
    std::deque<DocumentObject*> objs;

    if (objectMap) {
        objectMap->clear();
    }
    if (depList) {
        depList->clear();
    }

    auto getOutListFineGrained = [&admit](DocumentObject* obj, int op) {
        // Convert an OutListProp to a regular outlist with only DocumentObject*
        std::vector<DocumentObject*> outList;
        std::unordered_set<DocumentObject*> outListSet; // For O(1) avg lookup

        std::vector<DepEdge> outListProp = obj->getOutListProp(op);
        for (const auto& [objFrom, propFrom, objTo, propNameTo] : outListProp) {
            if (admit && !admit(objTo)) {
                continue;
            }
            // Add dependencies on HEAD
            if (propNameTo.empty()) {
                if (outListSet.insert(objTo).second) {
                    outList.push_back(objTo);
                }
                continue;
            }
            // Add additional dependencies on specific properties unless it is
            // an input property.  This to avoid over dependencies.
            if (!outListSet.contains(objTo) && !objTo->isInputProperty(propNameTo)) {
                outListSet.insert(objTo);
                outList.push_back(objTo);
            }
        }

        return outList;
    };

    const int op = ((options & Document::DepNoXLinked) != 0) ? DocumentObject::OutListNoXLinked : 0;
    for (auto obj : objectArray) {
        objs.push_back(obj);
        while (!objs.empty()) {
            auto objF = objs.front();
            objs.pop_front();
            if (!objF || outLists.contains(objF)) {
                continue;
            }
            if (!(admit ? admit(objF) : objF->isAttachedToDocument())) {
                continue;
            }

            if (touchCheck) {
                if (objF->isTouched() || (objF->mustExecute() != 0)) {
                    // early termination on touch check
                    *touchCheck = true;
                    return;
                }
            }
            if (depObjs) {
                depObjs->push_back(objF);
            }
            if (objectMap && depList) {
                (*objectMap)[objF] = add_vertex(*depList);
            }

            auto& outList = outLists[objF];
            if (GetApplication().isFineGrainedRecomputeEnabled()) {
                outList = getOutListFineGrained(objF, op);
            }
            else {
                outList = objF->getOutList(op);
            }
            objs.insert(objs.end(), outList.begin(), outList.end());
        }
    }

    if (objectMap && depList) {
        for (const auto& [key, objects] : outLists) {
            const auto from = objectMap->at(key);
            for (auto obj : objects) {
                const auto vertex = objectMap->find(obj);
                if (vertex != objectMap->end()) {
                    add_edge(from, vertex->second, *depList);
                }
            }
        }
    }
}

std::vector<DocumentObject*>
Document::getDependencyList(const std::vector<DocumentObject*>& objs, int options)
{
    return getDependencyListWithAdmission(objs, options, {});
}

std::vector<DocumentObject*> Document::getDependencyListWithAdmission(
    const std::vector<DocumentObject*>& objs, int options,
    const std::function<bool(const DocumentObject*)>& admit)
{
    std::vector<DocumentObject*> ret;
    if ((options & DepSort) == 0) {
        buildDependencyList(objs, options, &ret, nullptr, nullptr, nullptr, admit);
        return ret;
    }

    DependencyList depList;
    std::map<DocumentObject*, Vertex> objectMap;
    std::map<Vertex, DocumentObject*> vertexMap;

    buildDependencyList(objs, options, nullptr, &depList, &objectMap, nullptr, admit);

    for (auto& v : objectMap) {
        vertexMap[v.second] = v.first;
    }

    std::list<Vertex> make_order;
    try {
        boost::topological_sort(depList, std::front_inserter(make_order));
    }
    catch (const std::exception& e) {
        if ((options & DepNoCycle) != 0) {
            // Use boost::strong_components to find cycles. It groups strongly
            // connected vertices as components, and therefore each component
            // forms a cycle.
            std::vector<int> c(vertexMap.size());
            std::map<int, std::vector<Vertex>> components;
            boost::strong_components(
                depList,
                boost::make_iterator_property_map(c.begin(),
                                                  boost::get(boost::vertex_index, depList),
                                                  c[0]));
            for (size_t i = 0; i < c.size(); ++i) {
                components[c[i]].push_back(i);
            }

            FC_ERR("Dependency cycles: ");
            std::ostringstream ss;
            ss << '\n';
            for (auto& [key, vertexes] : components) {
                if (vertexes.size() == 1) {
                    // For components with only one member, we still need to
                    // check if there it is self looping.
                    auto it = vertexMap.find(vertexes[0]);
                    if (it == vertexMap.end()) {
                        continue;
                    }
                    // Try search the object in its own out list
                    for (auto obj : it->second->getOutList()) {
                        if (obj == it->second) {
                            ss << '\n' << it->second->getFullName() << '\n';
                            break;
                        }
                    }
                    continue;
                }
                // For components with more than one member, they form a loop together
                for (size_t i = 0; i < vertexes.size(); ++i) {
                    auto it = vertexMap.find(vertexes[i]);
                    if (it == vertexMap.end()) {
                        continue;
                    }
                    if (i % 6 == 0) {
                        ss << '\n';
                    }
                    ss << it->second->getFullName() << ", ";
                }
                ss << '\n';
            }
            FC_ERR(ss.str());
            FC_THROWM(Base::BadGraphError, e.what());
        }
        FC_ERR(e.what());
        ret = DocumentP::partialTopologicalSort(objs);
        std::reverse(ret.begin(), ret.end());
        return ret;
    }

    for (auto i = make_order.rbegin(); i != make_order.rend(); ++i) {
        ret.push_back(vertexMap[*i]);
    }
    return ret;
}

std::vector<Document*> Document::getDependentDocuments(const bool sort)
{
    return getDependentDocuments({this}, sort);
}

std::vector<Document*> Document::getDependentDocuments(std::vector<Document*> docs,
                                                       const bool sort)
{
    DependencyList depList;
    std::map<Document*, Vertex> docMap;
    std::map<Vertex, Document*> vertexMap;

    std::vector<Document*> ret;
    if (docs.empty()) {
        return ret;
    }

    auto outLists = PropertyXLink::getDocumentOutList();
    std::set<Document*> docSet;
    docSet.insert(docs.begin(), docs.end());
    if (sort) {
        for (auto doc : docs) {
            docMap[doc] = add_vertex(depList);
        }
    }
    while (!docs.empty()) {
        auto doc = docs.back();
        docs.pop_back();

        auto it = outLists.find(doc);
        if (it == outLists.end()) {
            continue;
        }

        const auto& vertex = docMap[doc];
        for (auto depDoc : it->second) {
            if (docSet.insert(depDoc).second) {
                docs.push_back(depDoc);
                if (sort) {
                    docMap[depDoc] = add_vertex(depList);
                }
            }
            add_edge(vertex, docMap[depDoc], depList);
        }
    }

    if (!sort) {
        ret.insert(ret.end(), docSet.begin(), docSet.end());
        return ret;
    }

    std::list<Vertex> make_order;
    try {
        boost::topological_sort(depList, std::front_inserter(make_order));
    }
    catch (const std::exception& e) {
        std::string msg("Document::getDependentDocuments: ");
        msg += e.what();
        throw Base::RuntimeError(msg);
    }

    for (auto& v : docMap) {
        vertexMap[v.second] = v.first;
    }
    for (auto rIt = make_order.rbegin(); rIt != make_order.rend(); ++rIt) {
        ret.push_back(vertexMap[*rIt]);
    }
    return ret;
}

/**
 * @brief Signal that object identifiers, typically a property or document object has been renamed.
 *
 * This function iterates through all document object in the document, and calls its
 * renameObjectIdentifiers functions.
 *
 * @param paths Map with current and new names
 */

void Document::renameObjectIdentifiers(
    const std::map<ObjectIdentifier, ObjectIdentifier>& paths,
    const std::function<bool(const DocumentObject*)>& selector) // NOLINT
{
    std::map<ObjectIdentifier, ObjectIdentifier> extendedPaths;

    auto it = paths.begin();
    while (it != paths.end()) {
        extendedPaths[it->first.canonicalPath()] = it->second.canonicalPath();
        ++it;
    }

    for (const auto object : d->objectArray) {
        if (selector(object)) {
            object->renameObjectIdentifiers(extendedPaths);
        }
    }
}

std::unique_ptr<RecomputeHandle> Document::recomputeAsync(
    const std::vector<DocumentObject*>& objs,
    const bool force,
    const int options,
    const RecomputeVenue venue,
    const DocumentRecomputeId admissionId,
    std::vector<DocumentRevisionObservation> expectedRevisions)
{
    if (d->executionLane && !isCollaborationOwnerThread()) {
        return d->executionLane->dispatchToOwner([&] {
            return recomputeAsync(objs,
                                  force,
                                  options,
                                  venue,
                                  admissionId,
                                  std::move(expectedRevisions));
        });
    }

    enforceAtomicPresentationMutationTarget(*this);
    if (d->collaborationSpreadsheetDerivedCache) {
        throw Base::RuntimeError("document recompute is blocked during native spreadsheet cache refresh");
    }

    const auto submitEmpty = [this, admissionId] {
        DocumentRecomputeRequest request;
        request.coalescingKey = "empty-document-recompute";
        const auto id = recomputeCoordinator().submit(std::move(request), admissionId);
        return std::make_unique<RecomputeHandle>(*this, id);
    };

    if (d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0
        || d->collaborationCompatibilityStructuralMutationGranted
        || d->collaborationDeferredRecomputeBlocked || d->undoing || d->rollback) {
        return submitEmpty();
    }
    if (testStatus(Document::PartialDoc)) {
        if (mustExecute()) {
            FC_WARN("Please reload partial document '" << Label.getValue()
                                                       << "' for recomputation.");
        }
        return submitEmpty();
    }
    if (testStatus(Document::Recomputing)) {
        FC_ERR("Recursive calling of recompute for document " << getName());
        return submitEmpty();
    }
    if (!force && testStatus(Document::SkipRecompute)) {
        signalSkipRecompute(*this, objs);
        return submitEmpty();
    }

    static thread_local std::set<const Document*> activeSubmissions;
    if (!activeSubmissions.insert(this).second) {
        throw Base::RuntimeError("reentrant document recompute submission is not supported");
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        activeSubmissions.erase(this);
    };

    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::BeforeRecompute});
    }
    else {
        signalBeforeRecompute(*this);
    }

    // An eager commit bypasses SkipRecompute, but must not force clean
    // branches merely because they share a container or an upstream input
    // with the edited object. Keep explicit force semantics for ordinary
    // recompute callers; the derived pass selects dirty work and downstream
    // dependents only.
    const bool forceFeatureExecution = force && !collaborationDerivedRecomputeGranted();
    // Pointer identity against the owning array. containsObject() and getDocument()
    // both dereference, so a foreign object named by the caller must be dropped
    // before dependency collection, not after it.
    const std::unordered_set<DocumentObject*> documentObjects(
        d->objectArray.begin(), d->objectArray.end());
    std::vector<DocumentObject*> requested;
    requested.reserve(objs.size());
    for (auto* object : objs) {
        if (documentObjects.contains(object)) {
            requested.push_back(object);
        }
    }
    const auto ordered = [&] {
        // Foreign retirement serializes against the dependent document's
        // commit mutex before changing its link properties. Keep those
        // properties stable from outgoing capture through admission.
        std::lock_guard lock(collaborationCommitMutex());
        RecomputeDependencyRead read(*this);
        return getDependencyListWithAdmission(
            objs.empty() ? d->objectArray : requested, DepSort | options,
            [&read](const DocumentObject* object) { return read.admit(object); });
    }();
    // Legacy recompute decides whether each downstream object must execute
    // only after its upstream dependencies have committed.  A detached plan
    // must therefore include the in-document downstream closure of every
    // object that is dirty at capture time; otherwise a dependency that is
    // clean now can be touched by an upstream result after the immutable plan
    // has already omitted it.
    std::unordered_set<DocumentObject*> scheduled;
    scheduled.reserve(ordered.size());
    for (auto* object : ordered) {
        if (!documentObjects.contains(object)) {
            continue;
        }
        if (!object->isAttachedToDocument()
            || object->getDocument() != this
            || (!forceFeatureExecution && !object->isTouched() && object->mustRecompute() == 0)) {
            continue;
        }
        scheduled.insert(object);
        for (auto* dependent : object->getInListRecursive()) {
            if (!documentObjects.contains(dependent)) {
                continue;
            }
            if (dependent->isAttachedToDocument() && dependent->getDocument() == this) {
                scheduled.insert(dependent);
            }
        }
    }
    std::vector<DocumentObject*> selected;
    selected.reserve(ordered.size());
    for (auto* object : ordered) {
        if (!documentObjects.contains(object)) {
            continue;
        }
        if (object->isAttachedToDocument() && object->getDocument() == this
            && scheduled.contains(object)) {
            // A partial recompute must retain diagnostics for native error
            // objects outside its plan, so unrelated compatibility repairs
            // preserve the same terminal error boundary.
            d->clearRecomputeLog(object);
            selected.push_back(object);
        }
    }

    Internal::ensureGenericIsolatedRecomputeRegistered();
    auto request = Internal::makeGenericIsolatedRecomputeRequest(
        *this,
        selected,
        "App::Document::recomputeAsync isolated compatibility facade",
        "generic-document:",
        !collaborationDerivedRecomputeGranted(),
        forceFeatureExecution,
        // The coordinator's own derived pass inside a structural commit is
        // still isolated: each node is a prepared edit applied through
        // commitDerivedRecomputeInActiveTransaction(), not a second legacy
        // recompute loop. Venue follows the caller; the default owner thread
        // avoids one FreeCADCmd spawn per feature, which neither an
        // interactive session nor the test suite can carry.
        //
        // Either way a target that does not opt into worker execution falls
        // back to the owner thread inside GenericIsolatedRecompute.cpp:1714.
        /*ownerThreadExecution=*/venue == RecomputeVenue::OwnerThread);
    if (collaborationDerivedRecomputeGranted()) {
        for (auto& node : request.features) {
            node.intent.arguments.emplace("derived_coordinator_recompute", "1");
        }
    }
    request.expectedRevisions = std::move(expectedRevisions);
    request.coalescingKey += force ? "force;" : "normal;";
    request.coalescingKey += "options=" + std::to_string(options) + ";";
    const auto id = recomputeCoordinator().submit(std::move(request), admissionId);
    return std::make_unique<RecomputeHandle>(*this, id);
}

void Document::finalizeDetachedRecompute(const DocumentRecomputeSnapshot& snapshot)
{
    std::vector<DocumentObject*> recomputed;
    recomputed.reserve(snapshot.features.size());
    for (const auto& node : snapshot.features) {
        auto* object = getObject(node.featureId.c_str());
        if (!object) {
            continue;
        }
        recomputed.push_back(object);
        if (node.state == DocumentRecomputeFeatureState::Committed) {
            if (d->collaborationCommitNotificationBarrier) {
                d->collaborationDeferredNotifications.push_back(
                    {CollaborationDeferredNotificationKind::RecomputedObject, object});
            }
            else {
                signalRecomputedObject(*object);
            }
            continue;
        }
        const std::string diagnostic = node.diagnostic.empty()
            ? "isolated document recompute did not commit"
            : node.diagnostic;
        d->addRecomputeLog(diagnostic.c_str(), object);
    }
    invokeDocumentPresentationBoundary(*this);
    if (d->collaborationCommitNotificationBarrier) {
        CollaborationDeferredNotification notification {
            CollaborationDeferredNotificationKind::Recomputed};
        notification.objects = recomputed;
        d->collaborationDeferredNotifications.push_back(std::move(notification));
    }
    else {
        signalRecomputed(*this, recomputed);
    }
    finalizeCollaborationRecomputeTeardown();
}

void Document::finalizeEmptyDetachedRecompute()
{
    if (d->collaborationCommitNotificationBarrier) {
        d->collaborationDeferredNotifications.push_back(
            {CollaborationDeferredNotificationKind::BeforeRecompute});
    }
    else {
        signalBeforeRecompute(*this);
    }

    DocumentRecomputeSnapshot snapshot;
    snapshot.state = DocumentRecomputeState::Completed;
    snapshot.progress = 1.0;
    finalizeDetachedRecompute(snapshot);
}

void Document::finalizeCollaborationRecomputeTeardown()
{
    // A deletion observer can request a nested recompute while the outer pass
    // is draining pending removals.  The outer pass owns that teardown and is
    // the only pass allowed to publish the subsequent stable notifications.
    if (d->collaborationRecomputeTeardownDepth.load(std::memory_order_acquire) != 0) {
        return;
    }

    // Pin every published document before dereferencing its private state.
    // The same lifetime gate backs Application::closeDocument(), which seals
    // and drains it, so a GUI close cannot destroy a captured document between
    // this capture and the teardown that uses its pointer. This document is
    // already protected by its own lane and is not looked up through the
    // registry.
    std::vector<std::unique_ptr<DocumentCollaborationService::LifecyclePin>> teardownPins;
    std::vector<Document*> teardownDocuments {this};
    for (const auto& gate : GetApplication().activeCollaborationServiceLifetimeGates()) {
        auto pin = std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
        auto* teardownDocument = pin->document();
        if (!teardownDocument || teardownDocument == this) {
            continue;
        }
        teardownDocuments.push_back(teardownDocument);
        teardownPins.push_back(std::move(pin));
    }
    // Match the name ordering of the former application map traversal so the
    // pending-removal drain and stable notification order stay unchanged.
    std::sort(teardownDocuments.begin(),
              teardownDocuments.end(),
              [](const Document* left, const Document* right) {
                  return std::string(left->getName()) < std::string(right->getName());
              });
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    invokeRecomputeTeardownListCapture(*this);
#endif
    std::size_t protectedDocumentCount = 0;
    try {
        for (auto* teardownDocument : teardownDocuments) {
            const auto previous =
                teardownDocument->d->collaborationStableNotificationDepth.fetch_add(
                    1, std::memory_order_acq_rel);
            if (previous == std::numeric_limits<unsigned int>::max()) {
                teardownDocument->d->collaborationStableNotificationDepth.fetch_sub(
                    1, std::memory_order_release);
                throw Base::RuntimeError(
                    "recompute teardown lifecycle depth overflow");
            }
            ++protectedDocumentCount;
        }
    }
    catch (...) {
        for (std::size_t index = 0; index < protectedDocumentCount; ++index) {
            teardownDocuments[index]->d->collaborationStableNotificationDepth.fetch_sub(
                1, std::memory_order_release);
            notifyDocumentExecutionLaneCloseAdmissionReleased(*teardownDocuments[index]);
        }
        throw;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        for (auto* teardownDocument : teardownDocuments) {
            teardownDocument->d->collaborationStableNotificationDepth.fetch_sub(
                1, std::memory_order_release);
            notifyDocumentExecutionLaneCloseAdmissionReleased(*teardownDocument);
        }
    };

    std::size_t readinessProtectedDocumentCount = 0;
    try {
        for (auto* teardownDocument : teardownDocuments) {
            const auto previous =
                teardownDocument->d->collaborationRecomputeTeardownDepth.fetch_add(
                    1, std::memory_order_acq_rel);
            if (previous == std::numeric_limits<unsigned int>::max()) {
                teardownDocument->d->collaborationRecomputeTeardownDepth.fetch_sub(
                    1, std::memory_order_release);
                throw Base::RuntimeError(
                    "recompute teardown readiness depth overflow");
            }
            ++readinessProtectedDocumentCount;
        }
    }
    catch (...) {
        for (std::size_t index = 0;
             index < readinessProtectedDocumentCount;
             ++index) {
            teardownDocuments[index]->d->collaborationRecomputeTeardownDepth.fetch_sub(
                1, std::memory_order_release);
        }
        throw;
    }
    bool teardownReadinessActive = true;
    BOOST_SCOPE_EXIT_ALL(&) {
        if (teardownReadinessActive) {
            for (auto* teardownDocument : teardownDocuments) {
                teardownDocument->d->collaborationRecomputeTeardownDepth.fetch_sub(
                    1, std::memory_order_release);
            }
        }
    };

    std::vector<Document*> drainedPendingRemovalDocuments;
    for (auto* document : teardownDocuments) {
        decltype(document->d->pendingRemove) objects;
        objects.swap(document->d->pendingRemove);
        if (!objects.empty()) {
            const bool previousProcessing =
                document->d->pendingRemovalProcessing.exchange(
                    true, std::memory_order_acq_rel);
            BOOST_SCOPE_EXIT_ALL(&) {
                document->d->pendingRemovalProcessing.store(
                    previousProcessing, std::memory_order_release);
            };
            for (auto& object : objects) {
                auto* const pendingObject = object.getObject();
                const auto retainIfStillPending = [&] {
                    if (pendingObject && object.getObject() == pendingObject
                        && std::ranges::find(document->d->pendingRemove, object)
                            == document->d->pendingRemove.end()) {
                        document->d->pendingRemove.push_back(object);
                    }
                };
                try {
                    if (pendingObject) {
                        pendingObject->getDocument()->removeObject(
                            pendingObject->getNameInDocument());
                    }
                    retainIfStillPending();
                }
                catch (Base::Exception& error) {
                    error.reportException();
                    FC_ERR("error when removing object "
                           << object.getDocumentName() << '#' << object.getObjectName());
                    retainIfStillPending();
                }
                catch (const std::exception& error) {
                    FC_ERR("error when removing object "
                           << object.getDocumentName() << '#' << object.getObjectName()
                           << ": " << error.what());
                    retainIfStillPending();
                }
                catch (...) {
                    FC_ERR("unknown error when removing object "
                           << object.getDocumentName() << '#' << object.getObjectName());
                    retainIfStillPending();
                }
            }
        }
        if (!objects.empty() && document->d->pendingRemove.empty()) {
            drainedPendingRemovalDocuments.push_back(document);
        }
    }

    for (auto* teardownDocument : teardownDocuments) {
        teardownDocument->d->collaborationRecomputeTeardownDepth.fetch_sub(
            1, std::memory_order_release);
    }
    teardownReadinessActive = false;

    if (d->pendingRemove.empty()
        && std::ranges::find(drainedPendingRemovalDocuments, this)
            == drainedPendingRemovalDocuments.end()) {
        drainedPendingRemovalDocuments.push_back(this);
    }
    for (auto* stableDocument : drainedPendingRemovalDocuments) {
        if (stableDocument->d->collaborationCommitNotificationBarrier) {
            stableDocument->d->collaborationDeferredNotifications.push_back(
                {CollaborationDeferredNotificationKind::BecameStable});
        }
        else if (stableDocument->getMutationReadiness().ready) {
            stableDocument->emitCollaborationBecameStable();
        }
    }
}

int Document::recompute(const std::vector<DocumentObject*>& objs,
                        const bool force,
                        bool* hasError,
                        const int options)
{
    // On the GUI thread recomputeAsync() and RecomputeHandle::wait() hop to the
    // document owner and wait without running the Qt event loop (see
    // DocumentExecutionLane::dispatchToOwner()), so this stays synchronous.

    // The legacy loop ran its topologically sorted plan up to twice --
    // "maximum two passes to allow some form of dependency inversion".
    // Settling an object touches its dependents, and a dependent the single
    // ordered pass has already walked past is then left stale: a chain that
    // reaches a dependent through an input property orders the writer after
    // the reader, so it only lands on the second pass. The coordinator runs
    // one plan per submission, so a second pass is a second submission.
    //
    // A pass is only repeated when something is still touched, so the ordinary
    // recompute that settles everything the first time still submits once. An
    // explicit object list is judged on that list alone: a partial recompute
    // deliberately leaves the dependents it touched for a later recompute, and
    // must not chase them here.
    //
    // Finalization publishes signalRecomputed and drains pending removals
    // before wait() returns, so a requested input may already be destroyed.
    // Retain its document identity instead of the raw pointer, then resolve the
    // survivors on the owner thread before the touched check and any second
    // submission. An object re-created under the same name has a new id and is
    // not the requested input.
    struct InputIdentity
    {
        const Document* document;
        long id;
    };
    std::vector<InputIdentity> inputIdentities;
    inputIdentities.reserve(objs.size());
    for (const auto* object : objs) {
        inputIdentities.push_back(
            {object ? object->getDocument() : nullptr, object ? object->getID() : 0});
    }
    const bool explicitInputs = !objs.empty();

    struct PostPassInputs
    {
        std::vector<DocumentObject*> surviving;
        bool stillTouched {false};
    };
    const auto resolvePostPassInputs = [this, explicitInputs, &inputIdentities]() {
        const auto resolve = [this, explicitInputs, &inputIdentities]() {
            PostPassInputs result;
            const auto touched = [](const DocumentObject* object) {
                return object && object->isAttachedToDocument() && object->isTouched();
            };
            if (!explicitInputs) {
                result.stillTouched = std::ranges::any_of(d->objectArray, touched);
                return result;
            }
            result.surviving.reserve(inputIdentities.size());
            for (const auto& identity : inputIdentities) {
                if (identity.document != this) {
                    continue;
                }
                auto* object = getObjectByID(identity.id);
                if (!object) {
                    continue;
                }
                result.surviving.push_back(object);
                result.stillTouched = result.stillTouched || touched(object);
            }
            return result;
        };
        if (d->executionLane && !isCollaborationOwnerThread()) {
            return d->executionLane->dispatchToOwner(resolve);
        }
        return resolve();
    };

    int recomputed = 0;
    bool failed = false;
    std::vector<DocumentObject*> inputs = objs;
    for (int pass = 0; pass < 2; ++pass) {
        auto handle = recomputeAsync(inputs, force, options);
        auto snapshot = handle->wait(std::chrono::minutes(6));
        if (!snapshot.terminal()) {
            static_cast<void>(
                handle->cancel("document recompute compatibility wait timed out"));
            snapshot = handle->wait(std::chrono::seconds(30));
        }
        failed = failed || snapshot.state != DocumentRecomputeState::Completed;
        // The legacy loop counted the objects it executed, not the nodes it
        // settled. A feature whose only change was a Prop_NoRecompute property
        // is settled without ever running execute(), and reporting it here
        // would tell the caller a recompute happened when none did.
        recomputed += static_cast<int>(std::ranges::count_if(
            snapshot.features, [](const DocumentRecomputeFeatureSnapshot& feature) {
                const bool terminalFeature =
                    feature.state == DocumentRecomputeFeatureState::Committed
                    || feature.state == DocumentRecomputeFeatureState::Failed;
                return terminalFeature && feature.executed;
            }));
        if (failed || pass == 1) {
            break;
        }
        auto postPass = resolvePostPassInputs();
        if (!postPass.stillTouched) {
            break;
        }
        inputs = std::move(postPass.surviving);
    }
    if (hasError) {
        *hasError = failed;
    }
    return recomputed;
}

/*!
  Does almost the same as topologicalSort() until no object with an input degree of zero
  can be found. It then searches for objects with an output degree of zero until neither
  an object with input or output degree can be found. The remaining objects form one or
  multiple cycles.
  An alternative to this method might be:
  https://en.wikipedia.org/wiki/Tarjan%E2%80%99s_strongly_connected_components_algorithm
 */
std::vector<DocumentObject*>
DocumentP::partialTopologicalSort(const std::vector<DocumentObject*>& objects)
{
    std::vector<DocumentObject*> ret;
    ret.reserve(objects.size());
    // pairs of input and output degree
    std::map<DocumentObject*, std::pair<int, int>> countMap;

    for (auto objectIt : objects) {
        // Locked unique snapshot. Copying getInList() races a foreign backlink writer.
        const auto in = objectIt->getInListEx(false);

        // we need outlist with unique entries
        auto out = objectIt->getOutList();
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());

        countMap[objectIt] = std::make_pair(in.size(), out.size());
    }

    std::list<DocumentObject*> degIn;
    std::list<DocumentObject*> degOut;

    bool removeVertex = true;
    while (removeVertex) {
        removeVertex = false;

        // try input degree
        auto degInIt = find_if(countMap.begin(),
                               countMap.end(),
                               [](std::pair<DocumentObject*, std::pair<int, int>> vertex) -> bool {
                                   return vertex.second.first == 0;
                               });

        if (degInIt != countMap.end()) {
            removeVertex = true;
            degIn.push_back(degInIt->first);
            degInIt->second.first = degInIt->second.first - 1;

            // we need outlist with unique entries
            auto out = degInIt->first->getOutList();
            std::sort(out.begin(), out.end());
            out.erase(std::unique(out.begin(), out.end()), out.end());

            for (auto outListIt : out) {
                auto outListMapIt = countMap.find(outListIt);
                if (outListMapIt != countMap.end()) {
                    outListMapIt->second.first = outListMapIt->second.first - 1;
                }
            }
        }
    }

    // make the output degree negative if input degree is negative
    // to mark the vertex as processed
    for (auto& [obj, pair] : countMap) {
        if (pair.first < 0) {
            pair.second = -1;
        }
    }

    removeVertex = degIn.size() != objects.size();
    while (removeVertex) {
        removeVertex = false;

        auto degOutIt = std::find_if(countMap.begin(),
                                     countMap.end(),
                                     [](std::pair<DocumentObject*, std::pair<int, int>> vertex) -> bool {
                                         return vertex.second.second == 0;
                                     });

        if (degOutIt != countMap.end()) {
            removeVertex = true;
            degOut.push_front(degOutIt->first);
            degOutIt->second.second = degOutIt->second.second - 1;

            // Locked unique snapshot. Copying getInList() races a foreign backlink writer.
            const auto in = degOutIt->first->getInListEx(false);

            for (auto inListIt : in) {
                auto inListMapIt = countMap.find(inListIt);
                if (inListMapIt != countMap.end()) {
                    inListMapIt->second.second = inListMapIt->second.second - 1;
                }
            }
        }
    }

    // at this point we have no root object any more
    for (auto countIt : countMap) {
        if (countIt.second.first > 0 && countIt.second.second > 0) {
            degIn.push_back(countIt.first);
        }
    }

    ret.insert(ret.end(), degIn.begin(), degIn.end());
    ret.insert(ret.end(), degOut.begin(), degOut.end());

    return ret;
}

std::vector<DocumentObject*>
DocumentP::topologicalSort(const std::vector<DocumentObject*>& objects) const
{
    // topological sort algorithm described here:
    // https://de.wikipedia.org/wiki/Topologische_Sortierung#Algorithmus_f.C3.BCr_das_Topologische_Sortieren
    std::vector<DocumentObject*> ret;
    ret.reserve(objects.size());
    std::map<DocumentObject*, int> countMap;

    for (auto objectIt : objects) {
        // We now support externally linked objects
        // if(!obj->isAttachedToDocument() || obj->getDocument()!=this)
        if (!objectIt->isAttachedToDocument()) {
            continue;
        }
        // Locked unique snapshot. Copying getInList() races a foreign backlink writer.
        const auto in = objectIt->getInListEx(false);

        countMap[objectIt] = in.size();
    }

    auto rootObjeIt = std::find_if(countMap.begin(),
                                   countMap.end(),
                                   [](std::pair<DocumentObject*, int> count) -> bool {
                                       return count.second == 0;
                                   });

    if (rootObjeIt == countMap.end()) {
        std::cerr << "Document::topologicalSort: cyclic dependency detected (no root object)" << '\n';
        return ret;
    }

    while (rootObjeIt != countMap.end()) {
        rootObjeIt->second = rootObjeIt->second - 1;

        // we need outlist with unique entries
        auto out = rootObjeIt->first->getOutList();
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());

        for (auto outListIt : out) {
            auto outListMapIt = countMap.find(outListIt);
            if (outListMapIt != countMap.end()) {
                outListMapIt->second = outListMapIt->second - 1;
            }
        }
        ret.push_back(rootObjeIt->first);

        rootObjeIt = find_if(countMap.begin(),
                             countMap.end(),
                             [](std::pair<DocumentObject*, int> count) -> bool {
                                 return count.second == 0;
                             });
    }

    return ret;
}

std::vector<DocumentObject*> Document::topologicalSort() const
{
    return d->topologicalSort(d->objectArray);
}

const char* Document::getErrorDescription(const DocumentObject* Obj) const
{
    return d->findRecomputeLog(Obj);
}

// call the recompute of the Feature and handle the exceptions and errors.
int Document::_recomputeFeature(DocumentObject* Feat) // NOLINT
{
    FC_LOG("Recomputing " << Feat->getFullName());

    if (!DocumentWouldBlock::isGuiThread()
        && !isCollaborationOwnerThread()
        && Feat->requiresDocumentThreadExecutionDeclaration()
        && !Feat->declaresDocumentThreadExecution()) {
        d->addRecomputeLog(
            "Python feature must declare supportsDocumentThreadExecution() before lane execution",
            Feat);
        return 1;
    }

    DocumentObjectExecReturn* returnCode = nullptr;
    try {
        returnCode = Feat->ExpressionEngine.execute(PropertyExpressionEngine::ExecuteNonOutput);
        if (returnCode == DocumentObject::StdReturn) {
            returnCode = Feat->recompute();
            if (returnCode == DocumentObject::StdReturn) {
                returnCode =
                    Feat->ExpressionEngine.execute(PropertyExpressionEngine::ExecuteOutput);
            }
        }
    }
    catch (Base::AbortException& e) {
        e.reportException();
        FC_LOG("Failed to recompute " << Feat->getFullName() << ": " << e.what());
        d->addRecomputeLog("User abort", Feat);
        return -1;
    }
    catch (const Base::MemoryException& e) {
        FC_ERR("Memory exception in " << Feat->getFullName() << " thrown: " << e.what());
        d->addRecomputeLog("Out of memory exception", Feat);
        return 1;
    }
    catch (Base::Exception& e) {
        e.reportException();
        FC_LOG("Failed to recompute " << Feat->getFullName() << ": " << e.what());
        d->addRecomputeLog(e.what(), Feat);
        return 1;
    }
    catch (std::exception& e) {
        FC_ERR("Exception in " << Feat->getFullName() << " thrown: " << e.what());
        d->addRecomputeLog(e.what(), Feat);
        return 1;
    }
#ifndef FC_DEBUG
    catch (...) {
        FC_ERR("Unknown exception in " << Feat->getFullName() << " thrown");
        d->addRecomputeLog("Unknown exception!", Feat);
        return 1;
    }
#endif

    if (returnCode == DocumentObject::StdReturn) {
        Feat->resetError();
    }
    else {
        returnCode->Which = Feat;
        d->addRecomputeLog(returnCode);
        FC_LOG("Failed to recompute " << Feat->getFullName() << ": " << returnCode->Why);
        return 1;
    }
    return 0;
}

bool Document::recomputeFeature(DocumentObject* feature, bool recursive)
{
    // The coordinator loop below runs on the calling thread. On the GUI thread
    // run it on the document owner instead and wait without the Qt event loop
    // (synchronous compatibility, see DocumentExecutionLane::dispatchToOwner()).
    if (d->executionLane && !isCollaborationOwnerThread() && DocumentWouldBlock::isGuiThread()) {
        Internal::SetterOwnerDispatchScope setterOwnerDispatch(*this);
        return d->executionLane->dispatchToOwner(
            [this, feature, recursive] { return recomputeFeature(feature, recursive); });
    }
    enforceAtomicPresentationMutationTarget(*this);
    if (d->collaborationSpreadsheetDerivedCache) {
        throw Base::RuntimeError("spreadsheet derived cache callbacks cannot recursively recompute features");
    }

    // A feature that recomputes itself from inside its own execute() (CAM
    // operations do this after updateDepths() so StartDepth/FinalDepth pick up
    // the OpStartDepth/OpFinalDepth values they just wrote) only needs its
    // expressions refreshed. Upstream's nested _recomputeFeature() does exactly
    // that, and the Python feature's recursion guard skips the inner execute().
    // The feature is already executing, so it is not submitted again. This runs
    // ahead of the compatibility-commit check below: the coordinator executes
    // the feature inside that commit, which would otherwise turn the nested
    // call into a no-op.
    if (!recursive && feature && feature->getDocument() == this
        && feature->isAttachedToDocument() && feature->testStatus(ObjectStatus::Recompute)) {
        try {
            auto* ret = feature->ExpressionEngine.execute(PropertyExpressionEngine::ExecuteNonOutput);
            if (ret != DocumentObject::StdReturn) {
                ret->Which = feature;
                d->addRecomputeLog(ret);
                return false;
            }
        }
        catch (const Base::Exception& e) {
            d->addRecomputeLog(e.what(), feature);
            return false;
        }
        return feature->isValid();
    }

    // Match Document::recompute(): the coordinator owns the only recompute
    // that may execute object code for a structural compatibility commit.
    if (d->collaborationCompatibilityStructuralMutationGranted
        || d->collaborationDeferredRecomputeBlocked) {
        if (!recursive && feature && containsObject(feature)
            && feature->getDocument() == this && feature->isAttachedToDocument()) {
            if (auto refreshed = Internal::CollaborationStructuralMutationRecorder::
                    recomputeSpreadsheetCache(*this, *feature)) {
                return *refreshed;
            }
        }
        return true;
    }

    // verify that the feature is (active) part of the document
    if (!feature || !feature->isAttachedToDocument() || feature->getDocument() != this) {
        return false;
    }

    static thread_local std::set<const Document*> activeCompatibilityWaits;
    if (!activeCompatibilityWaits.insert(this).second) {
        d->addRecomputeLog("reentrant isolated feature recompute is not supported", feature);
        return false;
    }
    BOOST_SCOPE_EXIT_ALL(&) {
        activeCompatibilityWaits.erase(this);
    };

    try {
        Internal::ensureGenericIsolatedRecomputeRegistered();
        auto request = Internal::makeGenericIsolatedRecomputeRequest(
            *this, *feature, recursive, /*preserveLegacyRevisionSemantics=*/true,
            /*ownerThreadExecution=*/true);
        for (const auto& node : request.features) {
            if (auto* object = getObject(node.featureId.c_str())) {
                d->clearRecomputeLog(object);
            }
        }

        auto& coordinator = recomputeCoordinator();
        const auto recomputeId = coordinator.submit(std::move(request));
        const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::minutes(6);
        std::optional<DocumentRecomputeSnapshot> snapshot;
        while ((snapshot = coordinator.status(recomputeId)) && !snapshot->terminal()) {
            Internal::SetterOwnerDispatchScope setterOwnerDispatch(*this);
            static_cast<void>(coordinator.poll(recomputeId));
            if (QCoreApplication::instance()) {
                QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 5);
            }
            if (std::chrono::steady_clock::now() >= waitDeadline) {
                static_cast<void>(coordinator.cancel(
                    recomputeId, "isolated feature recompute compatibility wait timed out"));
                static_cast<void>(coordinator.poll(recomputeId));
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        snapshot = coordinator.status(recomputeId);
        if (!snapshot) {
            d->addRecomputeLog("isolated feature recompute result is unavailable", feature);
            return false;
        }

        bool succeeded = snapshot->state == DocumentRecomputeState::Completed;
        for (const auto& node : snapshot->features) {
            auto* object = getObject(node.featureId.c_str());
            if (!object) {
                succeeded = false;
                continue;
            }
            if (node.state == DocumentRecomputeFeatureState::Committed) {
                if (d->collaborationCommitNotificationBarrier) {
                    d->collaborationDeferredNotifications.push_back(
                        {CollaborationDeferredNotificationKind::RecomputedObject, object});
                }
                else {
                    signalRecomputedObject(*object);
                }
            }
            else {
                const std::string diagnostic = node.diagnostic.empty()
                    ? "isolated feature recompute did not commit"
                    : node.diagnostic;
                d->addRecomputeLog(diagnostic.c_str(), object);
                succeeded = false;
            }
        }
        return succeeded;
    }
    catch (const Base::Exception& error) {
        d->addRecomputeLog(error.what(), feature);
    }
    catch (const std::exception& error) {
        d->addRecomputeLog(error.what(), feature);
    }
    catch (...) {
        d->addRecomputeLog("isolated feature recompute failed with an unknown exception", feature);
    }
    return false;
}

DocumentObject* Document::addObject(
    std::string_view sType,
    const char* pObjectName,
    const bool isNew,
    const char* viewType,
    const bool isPartial
)
{
    std::string mutation = "addObject(";
    mutation += sType;
    mutation += ")";
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, mutation.c_str());
    const Base::Type type =
        Base::Type::getTypeIfDerivedFrom(sType, DocumentObject::getClassTypeId(), true);
    if (type.isBad()) {
        std::stringstream str;
        str << "Document::addObject: '" << sType << "' is not a document object type";
        throw Base::TypeError(str.str());
    }

    void* typeInstance = type.createInstance();
    if (!typeInstance) {
        return nullptr;
    }

    auto* pcObject = static_cast<DocumentObject*>(typeInstance);
    pcObject->setDocument(this);

    const bool attached = _addObject(pcObject,
               pObjectName,
               AddObjectOption::SetNewStatus
                   | (isPartial ? AddObjectOption::SetPartialStatus : AddObjectOption::UnsetPartialStatus)
                   | (isNew ? AddObjectOption::DoSetup : AddObjectOption::None)
                   | AddObjectOption::ActivateObject,
               viewType);

    // A synchronous observer may have removed the newly created object.
    return attached ? pcObject : nullptr;
}

std::vector<DocumentObject*>
Document::addObjects(const char* sType, const std::vector<std::string>& objectNames, bool isNew)
{
    std::string mutation = "addObjects(";
    mutation += sType ? sType : "?";
    mutation += ")";
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, mutation.c_str());
    Base::Type type =
        Base::Type::getTypeIfDerivedFrom(sType, DocumentObject::getClassTypeId(), true);
    if (type.isBad()) {
        std::stringstream str;
        str << "'" << sType << "' is not a document object type";
        throw Base::TypeError(str.str());
    }

    std::vector<DocumentObject*> objects;
    objects.resize(objectNames.size());
    std::generate(objects.begin(), objects.end(), [&] {
        return static_cast<DocumentObject*>(type.createInstance());
    });
    // the type instance could be a null pointer, it is enough to check the first element
    if (!objects.empty() && !objects[0]) {
        objects.clear();
        return objects;
    }

    // A later object's observer can remove an earlier object. Record document
    // IDs while each result is live and resolve them after all notifications.
    std::vector<long> objectIds(objects.size(), 0);
    for (auto it = objects.begin(); it != objects.end(); ++it) {
        size_t index = std::distance(objects.begin(), it);
        DocumentObject* pcObject = *it;
        pcObject->setDocument(this);

        // Add the object but only activate the last one
        bool isLast = index == (objects.size() - 1);
        if (_addObject(pcObject,
                       objectNames[index].c_str(),
                       AddObjectOption::SetNewStatus
                           | (isNew ? AddObjectOption::DoSetup : AddObjectOption::None)
                           | (isLast ? AddObjectOption::ActivateObject : AddObjectOption::None))) {
            objectIds[index] = pcObject->getID();
        }
    }

    for (size_t index = 0; index < objects.size(); ++index) {
        objects[index] = objectIds[index] ? getObjectByID(objectIds[index]) : nullptr;
    }
    return objects;
}

bool Document::addObject(DocumentObject* obj, const char* name)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, "addObject(DocumentObject*)");
    if (obj->getDocument()) {
        throw Base::RuntimeError("Document object is already added to a document");
    }

    obj->setDocument(this);

    return _addObject(obj, name, AddObjectOption::SetNewStatus | AddObjectOption::ActivateObject);
}

void Document::retainObjectDuringCreationNotification(const DocumentObject* object)
{
    ++d->objectsDeliveringCreationNotifications[object];
}

void Document::releaseObjectDuringCreationNotification(const DocumentObject* object)
{
    const auto found = d->objectsDeliveringCreationNotifications.find(object);
    if (found == d->objectsDeliveringCreationNotifications.end()) {
        return;
    }
    if (found->second > 1) {
        --found->second;
        return;
    }
    d->objectsDeliveringCreationNotifications.erase(found);
    const auto retired = d->creationNotificationRetirements.find(object);
    if (retired != d->creationNotificationRetirements.end()) {
        // Keep the established backlink-teardown contract: Destroy is set
        // immediately before the object is actually deleted.
        retired->second->setStatus(ObjectStatus::Destroy, true);
        PropertyExpressionContainer::withdrawOwner(retired->second.get());
        d->creationNotificationRetirements.erase(retired);
    }
}

bool Document::isObjectDeliveringCreationNotification(const DocumentObject* object) const
{
    return d->objectsDeliveringCreationNotifications.contains(object);
}

bool Document::retainRetiredObjectDuringCreationNotification(DocumentObject* object)
{
    if (!isObjectDeliveringCreationNotification(object)) {
        return false;
    }
    if (!d->creationNotificationRetirements.contains(object)) {
        d->creationNotificationRetirements.emplace(
            object,
            std::unique_ptr<DocumentObject>(object)
        );
    }
    return true;
}

bool Document::_addObject(DocumentObject* pcObject, const char* pObjectName, AddObjectOptions options, const char* viewType)
{
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, "_addObject");
    // get unique name
    string ObjectName;
    if (!Base::Tools::isNullOrEmpty(pObjectName)) {
        ObjectName = getUniqueObjectName(pObjectName);
    }
    else {
        ObjectName = getUniqueObjectName(pcObject->getTypeId().getName());
    }
    const auto stableObjectIdentity = allocateCollaborationObjectIdentity();
    const std::string stableObjectIdentityString = std::to_string(stableObjectIdentity);
    const auto objectBoundaryEffects = classifyMutation({
        CollaborationMutationSource::ObjectAddition,
        MutationKind::AddObject,
        CollaborationPropertyFamily::NotApplicable,
        CollaborationContainerKind::DocumentObject,
        ObjectName,
        stableObjectIdentityString,
        {},
    });
    const auto publishObjectBoundary = [&] {
        if (d->collaborationCompatibilityStructuralMutationGranted) {
            d->collaborationObservedStructuralEffects.insert(
                d->collaborationObservedStructuralEffects.end(),
                objectBoundaryEffects.begin(),
                objectBoundaryEffects.end());
            d->collaborationObservedStructuralEffects.push_back(
                {DocumentRevisionKey::objectStructure(ObjectName),
                 stableObjectIdentityString});
        }
        if (collaborationRevisionPublicationSuppressed()) {
            return;
        }
        static_cast<void>(d->collaborationRevisions.publish(objectBoundaryEffects));
    };
    d->collaborationObjectIdentities.emplace(pcObject, stableObjectIdentity);
    if (d->collaborationImportDeferralActive && testStatus(Status::Importing)) {
        d->collaborationImportNewObjects.insert(pcObject);
    }
    // insert in the name map
    d->objectMap[ObjectName] = pcObject;
    try {
        d->objectNameManager.addExactName(ObjectName);
        // Cache the pointer to the name string in the Object (for performance of
        // DocumentObject::getNameInDocument()).
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            pcObject->pcNameInDocument = &(d->objectMap.find(ObjectName)->first);
            pcObject->_recomputeBacklinkTarget->nameInDocument = pcObject->pcNameInDocument;
        }
        registerLabel(pcObject->Label.getStrValue());

        if (pcObject->_Id == 0) {
            pcObject->_Id = ++d->lastObjectId;
        }
        d->objectIdMap[pcObject->_Id] = pcObject;
        d->objectArray.push_back(pcObject);
        {
            const auto* lane = executionLane();
            auto gate = lane ? collaborationService().lifetimeGate() : nullptr;
            const auto instanceId = lane ? lane->identity().documentInstanceId : 0;
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            const auto& target = pcObject->_recomputeBacklinkTarget;
            d->xlinkTargets.insert_or_assign(ObjectName, target);
            Internal::publishRecomputeObjectAttachment(target);
            auto& token = *target;
            token.lifetimeGate = std::move(gate);
            token.documentInstanceId = instanceId;
            token.objectId = pcObject->_Id;
            token.attachmentId = stableObjectIdentity;
            token.ownerDocument = this;
            token.attached = true;
        }
        d->collaborationInitializationSuppression.insert(pcObject);

        // Do no transactions if we do a rollback.
        if (!d->rollback) {
            _checkTransaction(nullptr, nullptr, __LINE__);
            if (d->activeUndoTransaction) {
                d->activeUndoTransaction->addObjectDel(pcObject);
            }
        }

        // If we are restoring, don't set the Label object now; it will be restored later. This is
        // to avoid potential duplicate label conflicts later.
        if (options.testFlag(AddObjectOption::SetNewStatus) && !d->StatusBits.test(Restoring)) {
            const std::string labelName = Base::Tools::isNullOrEmpty(pObjectName)
                ? ObjectName
                : Base::Tools::getIdentifier(pObjectName);
            pcObject->Label.setValue(labelName);
        }

        // Call the object-specific initialization
        if (!isPerformingTransaction() && options.testFlag(AddObjectOption::DoSetup)) {
            d->collaborationNewObjectStructuralSetup.insert(pcObject);
            pcObject->setupObject();
            d->collaborationNewObjectStructuralSetup.erase(pcObject);
        }

        if (options.testFlag(AddObjectOption::SetNewStatus)) {
            pcObject->setStatus(ObjectStatus::New, true);
        }
        if (options.testFlag(AddObjectOption::SetPartialStatus)
            || options.testFlag(AddObjectOption::UnsetPartialStatus)) {
            pcObject->setStatus(
                ObjectStatus::PartialObject,
                options.testFlag(AddObjectOption::SetPartialStatus));
        }

        if (Base::Tools::isNullOrEmpty(viewType)) {
            viewType = pcObject->getViewProviderNameOverride();
        }
        pcObject->_pcViewProviderName = viewType ? viewType : "";
    }
    catch (...) {
        d->collaborationNewObjectStructuralSetup.erase(pcObject);
        d->collaborationInitializationSuppression.erase(pcObject);
        publishObjectBoundary();
        throw;
    }
    d->collaborationInitializationSuppression.erase(pcObject);

    publishObjectBoundary();

    // Creation, transaction-append, and activation notifications can run inline
    // on the GUI thread. Refuse close until this function returns so a reentrant
    // close cannot free the document or the new object before activation
    // finishes. This does not lock undo: an observer may still book a transaction.
    CloseExclusionScope closeGuard(*this);

    // A creation observer may remove the object it is being told about. Keep it
    // under document ownership until these notifications return; _removeObject
    // parks such an object in creationNotificationRetirements instead of
    // freeing it under the observer's reference. The guard also retires the
    // object after we have stopped using it here.
    retainObjectDuringCreationNotification(pcObject);
    const Base::ScopeGuard creationNotificationLifetime(
        [&] { releaseObjectDuringCreationNotification(pcObject); }
    );

    const auto objectIsStillAttached = [&] {
        const char* name = pcObject->getNameInDocument();
        if (!name) {
            return false;
        }
        const auto found = d->objectMap.find(name);
        return found != d->objectMap.end() && found->second == pcObject;
    };

    emitCollaborationNewObject(*pcObject);

    // The creation observer may have removed and retired the object. Do not
    // publish a transaction append or activate an object that is no longer
    // attached: without an undo transaction the pointer is already retired,
    // and with one it is a detached record that must not become active.
    if (!objectIsStillAttached()) {
        return false;
    }

    // do no transactions if we do a rollback!
    if (!d->rollback && d->activeUndoTransaction) {
        emitCollaborationTransactionAppendObject(*pcObject, d->activeUndoTransaction);

        // The transaction-append observer is another inline callback. It can
        // remove the object as well, so the attachment check has to run again
        // before the pointer is stored as active.
        if (!objectIsStillAttached()) {
            return false;
        }
    }

    if (options.testFlag(AddObjectOption::ActivateObject)) {
        d->activeObject = pcObject;
        emitCollaborationActivatedObject(*pcObject);
    }
    return objectIsStillAttached();
}

bool Document::containsObject(const DocumentObject* pcObject) const
{
    // We could look for the object in objectMap (keyed by object name),
    // or search in objectArray (a O(n) vector search) but looking by Id
    // in objectIdMap would be fastest.
    auto found = d->objectIdMap.find(pcObject->getID());
    return found != d->objectIdMap.end() && found->second == pcObject;
}

/// Remove an object out of the document
void Document::removeObject(const DocumentObject* object)
{
    if (object->getDocument() == this) {
        removeObject(object->getNameInDocument());
    }
}

static void requireInactiveLinkSetter(const DocumentObject* object)
{
    if (Internal::PropertyLinkSetterScope::owns(object)) {
        throw Base::RuntimeError("cannot remove an object while its link setter is active");
    }
}

/// Remove an object out of the document
void Document::removeObject(const char* sName)
{
    std::string mutation = "removeObject(";
    mutation += sName ? sName : "?";
    mutation += ")";
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, mutation.c_str());
    auto pos = d->objectMap.find(sName);
    if (pos == d->objectMap.end()){
        FC_MSG("Object " << sName << " already deleted in document " << getName());
        return;
    }

    requireInactiveLinkSetter(pos->second);

    if (pos->second->testStatus(ObjectStatus::Remove)) {
        FC_LOG("Avoid recursive deletion of " << pos->second->getFullName());
        return;
    }

    if (pos->second->testStatus(ObjectStatus::PendingRecompute)) {
        if (d->collaborationCompatibilityStructuralMutationGranted) {
            throw Base::RuntimeError(
                "structural compatibility mutation cannot defer removal of a pending-recompute object");
        }
        // TODO: shall we allow removal if there is active undo transaction?
        FC_MSG("pending remove of " << sName << " after recomputing document " << getName());
        d->pendingRemove.emplace_back(pos->second);
        return;
    }

    _removeObject(pos->second, RemoveObjectOption::MayRemoveWhileRecomputing | RemoveObjectOption::MayDestroyOutOfTransaction);
}
void Document::_removeObject(DocumentObject* pcObject, RemoveObjectOptions options)
{
    requireInactiveLinkSetter(pcObject);
    ensureCollaborationStructuralMutationAllowed(
        CollaborationStructuralMutationKind::Object, "_removeObject");
    if (!options.testFlag(RemoveObjectOption::MayRemoveWhileRecomputing) && testStatus(Document::Recomputing)) {
        FC_ERR("Cannot delete " << pcObject->getFullName() << " while recomputing");
        return;
    }

    const auto retiring = pcObject->_recomputeBacklinkTarget;
    XLinkObjectTransition retirement(*retiring);

    // Keep every affected dependent pinned and serialized through retirement.
    ExternalSourceAdmission<DocumentCollaborationService::LifecyclePin> dependentAdmission(
        *this,
        [](Document& dependent) -> std::recursive_mutex& {
            return dependent.collaborationCommitMutex();
        },
        [](const Document& dependent) {
            return dependent.collaborationLifecycleMutationBlocked()
                || dependent.d->collaborationCommitNotificationBarrier;
        });

    InternalTransactionLockScope tlock(*this);

    _checkTransaction(pcObject, nullptr, __LINE__);

    auto pos = d->objectMap.find(pcObject->getNameInDocument());
    if (pos == d->objectMap.end()) {
        FC_ERR("Internal error, could not find " << pcObject->getFullName() << " to remove");
        return;
    }

    // The object is still inside _addObject's creation notification. Detach it
    // normally, but do not free it while observers still hold its reference.
    const bool creationPending =
        d->objectsDeliveringCreationNotifications.contains(pcObject);

    if (options.testFlag(RemoveObjectOption::PreserveChildrenVisibility)
        && !d->rollback && d->activeUndoTransaction && pcObject->hasChildElement()) {
        // Preserve link group sub object global visibilities. Normally those
        // claimed object should be hidden in global coordinate space. However,
        // when the group is deleted, the user will naturally try to show the
        // children, which may now in the global space. When the parent is
        // undeleted, having its children shown in both the local and global
        // coordinate space is very confusing. Hence, we preserve the visibility
        // here
        for (auto& sub : pcObject->getSubObjects()) {
            if (sub.empty()) {
                continue;
            }
            if (sub[sub.size() - 1] != '.') {
                sub += '.';
            }
            auto sobj = pcObject->getSubObject(sub.c_str());
            if (sobj && sobj->getDocument() == this && !sobj->Visibility.getValue()) {
                d->activeUndoTransaction->addObjectChange(sobj, &sobj->Visibility);
            }
        }
    }

    if (d->activeObject == pcObject) {
        d->activeObject = nullptr;
    }

    const std::string removedObjectName = pos->first;
    const std::string removedObjectIdentity = collaborationObjectIdentity(*pcObject);
    const auto removalBoundaryEffects = classifyMutation({
        CollaborationMutationSource::ObjectRemoval,
        MutationKind::RemoveObject,
        CollaborationPropertyFamily::NotApplicable,
        CollaborationContainerKind::DocumentObject,
        removedObjectName,
        removedObjectIdentity,
        {},
    });
    const auto publishRemovalBoundary = [&] {
        if (d->collaborationCompatibilityStructuralMutationGranted) {
            d->collaborationObservedStructuralEffects.insert(
                d->collaborationObservedStructuralEffects.end(),
                removalBoundaryEffects.begin(),
                removalBoundaryEffects.end());
            d->collaborationObservedStructuralEffects.push_back(
                {DocumentRevisionKey::objectStructure(removedObjectName),
                 removedObjectIdentity});
        }
        if (collaborationRevisionPublicationSuppressed()) {
            return;
        }
        static_cast<void>(d->collaborationRevisions.publish(removalBoundaryEffects));
    };

    // Keep the object's own callbacks suppressed until every surviving structural mutation has
    // completed. Any exception after teardown still publishes the one removal boundary.
    d->collaborationInitializationSuppression.insert(pcObject);
    try {
        pcObject->setStatus(ObjectStatus::Remove, true);
        if (!d->undoing && !d->rollback) {
            pcObject->unsetupObject();
        }
        const bool transientObject = d->collaborationCommitNotificationBarrier
            && std::ranges::any_of(
                d->collaborationDeferredNotifications,
                [pcObject](const CollaborationDeferredNotification& notification) {
                    return notification.kind
                            == CollaborationDeferredNotificationKind::NewObject
                        && notification.object == pcObject;
                });
        if (!transientObject) {
            emitCollaborationDeletedObject(*pcObject);
            emitCollaborationTransactionRemoveObject(
                *pcObject, d->rollback ? nullptr : d->activeUndoTransaction);
        }
        breakDependency(pcObject, true);

        // TODO Check me if it's needed (2015-09-01, Fat-Zer)
        // Tip and TipName are internal parts of the removal boundary. Suppress only these
        // properties' own publications so observer-initiated mutations remain visible.
        if (Tip.getValue() == pcObject) {
            d->collaborationPropertyPublicationSuppression.insert(&Tip);
            d->collaborationPropertyPublicationSuppression.insert(&TipName);
            try {
                Tip.setValue(nullptr);
                TipName.setValue("");
            }
            catch (...) {
                d->collaborationPropertyPublicationSuppression.erase(&Tip);
                d->collaborationPropertyPublicationSuppression.erase(&TipName);
                throw;
            }
            d->collaborationPropertyPublicationSuppression.erase(&Tip);
            d->collaborationPropertyPublicationSuppression.erase(&TipName);
        }

        // remove from map
        pcObject->setStatus(ObjectStatus::Remove, false);  // Unset the bit to be on the safe side
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            d->xlinkTargets.erase(pos->first);
            Internal::withdrawRecomputeObjectAttachment(*pcObject->_recomputeBacklinkTarget);
            pcObject->_recomputeBacklinkTarget->attached = false;
            pcObject->_recomputeBacklinkTarget->ownerDocument = nullptr;
            pcObject->_recomputeBacklinkTarget->clearBinding();
        }
        d->objectIdMap.erase(pcObject->_Id);
        d->objectNameManager.removeExactName(pos->first);
        unregisterLabel(pcObject->Label.getStrValue());

        // When the open transaction recorded this creation itself, removing
        // the object in the same notification is net zero: cancel that record
        // so undo cannot resurrect it. A transaction opened by the observer
        // does not own the creation, so the removal is recorded normally and
        // the transaction retains the detached object for undo.
        const bool creationRecordedByTransaction =
            creationPending && !d->rollback && d->activeUndoTransaction
            && d->activeUndoTransaction->isObjectNew(pcObject);
        // During transaction replay the object being restored is still owned by
        // the transaction being applied: its New record is what
        // TransactionDocumentObject::applyNew backlink updates and the later
        // applyChn pass operate on. Keep it alive detached and let that
        // transaction's destructor delete it after the replay finishes.
        const bool replayRetainsCreation =
            creationRecordedByTransaction && d->undoing;

        // Capture the container address while the object is still alive.
        const PropertyContainer* const objectContainer = pcObject;

        // do no transactions if we do a rollback!
        if (!d->rollback && d->activeUndoTransaction) {
            if (creationRecordedByTransaction) {
                static_cast<void>(d->activeUndoTransaction->cancelObjectNew(pcObject));
            }
            else {
                d->activeUndoTransaction->addObjectNew(pcObject);
            }
        }

        std::unique_ptr<DocumentObject> tobedestroyed;
        if (creationPending) {
            // Only a net-zero creation or a removal without any retaining
            // transaction retires the object. Otherwise addObjectNew() above
            // handed a detached object to the observer's transaction, or the
            // replay transaction still owns it until it is destroyed.
            if (!replayRetainsCreation
                && (d->rollback || !d->activeUndoTransaction || creationRecordedByTransaction)) {
                tobedestroyed.reset(pos->second);
            }
        }
        else if ((options.testFlag(RemoveObjectOption::MayDestroyOutOfTransaction) && !d->rollback && !d->activeUndoTransaction)
            || (options.testFlag(RemoveObjectOption::DestroyOnRollback) && d->rollback)) {
            // if not saved in undo -> delete object later
            std::unique_ptr<DocumentObject> delobj(pos->second);
            tobedestroyed.swap(delobj);
            tobedestroyed->setStatus(ObjectStatus::Destroy, true);
        }

        for (auto it = d->objectArray.begin(); it != d->objectArray.end(); ++it) {
            if (*it == pcObject) {
                d->objectArray.erase(it);
                break;
            }
        }

        // In case the object gets deleted the pointer must be nullified
        if (tobedestroyed || creationPending) {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            pcObject->pcNameInDocument = nullptr;
            pcObject->_recomputeBacklinkTarget->nameInDocument = nullptr;
        }

        if (tobedestroyed && !creationPending) {
            PropertyExpressionContainer::withdrawOwner(tobedestroyed.get());
        }

        if (creationPending && tobedestroyed) {
            // The creation callback removed the object it was notified about.
            // creationPending means the pin below is held, so the document
            // takes ownership and destroys it only after the outermost
            // notification returns. A nested removal may already have parked
            // it; that path keeps the existing owner.
            static_cast<void>(
                retainRetiredObjectDuringCreationNotification(tobedestroyed.release())
            );
        }

        // Erase last to avoid invalidating pcObject->pcNameInDocument
        // when it is still needed in Transaction::addObjectNew
        {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            retiring->nameInDocument = nullptr;
            d->objectMap.erase(pos);
        }
        d->collaborationImportNewObjects.erase(pcObject);
        if (transientObject) {
            static_cast<void>(discardCollaborationTransientObjectNotifications(pcObject, objectContainer));
        }
    }
    catch (...) {
        // Removal callbacks and dependency cleanup can refuse a mutation. If
        // the object survived, release the recursion guard before returning
        // the error; a later native removeObject must be able to retry.
        if (getObject(removedObjectName.c_str()) == pcObject) {
            pcObject->setStatus(ObjectStatus::Remove, false);
        }
        d->collaborationPropertyPublicationSuppression.erase(&Tip);
        d->collaborationPropertyPublicationSuppression.erase(&TipName);
        d->collaborationInitializationSuppression.erase(pcObject);
        publishRemovalBoundary();
        throw;
    }
    d->collaborationInitializationSuppression.erase(pcObject);

    publishRemovalBoundary();
    d->collaborationObjectIdentities.erase(pcObject);
}

static std::vector<DocumentRevisionPublicationRequest>
documentClearPublicationRequests(const Document& document,
                                 const std::vector<DocumentObject*>& objects)
{
    std::vector<DocumentRevisionPublicationRequest> changes;
    changes.reserve(objects.size() * 2 + 2);
    for (const auto* object : objects) {
        if (!object || !object->getNameInDocument()) {
            continue;
        }
        const std::string objectName = object->getNameInDocument();
        const std::string stableObjectIdentity = document.collaborationObjectIdentity(*object);
        changes.push_back(
            {DocumentRevisionKey::objectExistence(objectName), stableObjectIdentity});
        changes.push_back(
            {DocumentRevisionKey::objectStructure(objectName), stableObjectIdentity});
    }
    if (!changes.empty()) {
        changes.push_back({DocumentRevisionKey::documentStructure(), std::nullopt});
        changes.push_back({DocumentRevisionKey::unknownModelMutation(), std::nullopt});
    }
    return changes;
}

void Document::breakDependency(DocumentObject* pcObject, const bool clear) // NOLINT
{
    // Nullify all dependent objects
    PropertyLinkBase::breakLinks(pcObject, d->objectArray, clear);
}

void Document::clearObjectDependenciesForDocumentTeardown()
{
    // clearDocument() deletes objectMap directly. Clear expression fine-grained
    // dependencies while every source and owner is still attached. This path
    // neither allocates nor invokes ordinary link-property notifications.
    for (auto* owner : d->objectArray) {
        owner->ExpressionEngine.breakLink(owner, true);
    }
    {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        for (auto* object : d->objectArray) {
            auto& target = *object->_recomputeBacklinkTarget;
            Internal::withdrawRecomputeObjectAttachment(target);
            target.attached = false;
            target.ownerDocument = nullptr;
            target.clearBinding();
        }
        d->xlinkTargets.clear();
    }
    for (auto* object : d->objectArray) {
        PropertyExpressionContainer::withdrawOwner(object);
    }
}

Document::XLinkObjectRead::XLinkObjectRead(
    Document& document,
    std::shared_ptr<void> pin,
    std::shared_ptr<Internal::RecomputeBacklinkTarget> target)
    : document(document)
    , pin(std::move(pin))
    , target(std::move(target))
{
    // Constructed under the backlink lock after validating the attachment.
    ++document.d->xlinkObjectReaders;
    ++this->target->xlinkReaders;
}

Document::XLinkObjectRead::~XLinkObjectRead()
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    --document.d->xlinkObjectReaders;
    --target->xlinkReaders;
}

DocumentObject* Document::XLinkObjectRead::object() const noexcept
{
    return target->object;
}

Document::XLinkObjectTransition::XLinkObjectTransition(Document& document)
    : XLinkObjectTransition(document.d->xlinkObjectReaders,
                            document.d->clearingXLinkObjects,
                            "Document objects are in use by an external link")
{
}

Document::XLinkObjectTransition::XLinkObjectTransition(Internal::RecomputeBacklinkTarget& target)
    : XLinkObjectTransition(target.xlinkReaders,
                            target.xlinkRetiring,
                            "Object is in use by an external link")
{
}

Document::XLinkObjectTransition::XLinkObjectTransition(const std::size_t& readerCount,
                                                       bool& transitionInProgress,
                                                       const char* message)
    : active(transitionInProgress)
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    if (readerCount > 0 || active) {
        throw Base::RuntimeError(message);
    }
    active = true;
}

Document::XLinkObjectTransition::~XLinkObjectTransition()
{
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    active = false;
}

void Document::requireReadableXLinkObjectsLocked() const
{
    if (d->clearingXLinkObjects) {
        throw Base::RuntimeError("Linked document objects are being replaced");
    }
}

std::unique_ptr<Document::XLinkObjectRead> Document::readXLinkObject(std::string_view name)
{
    auto pin = DocumentCollaborationService::LifecyclePin::acquireForXLink(
        collaborationService().lifetimeGate(), std::optional<const Document*>{this});
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    requireReadableXLinkObjectsLocked();
    const auto it = d->xlinkTargets.find(name);
    if (it == d->xlinkTargets.end()) {
        return {};
    }
    auto target = Internal::lockAttachedRecomputeTargetLocked(it->second);
    if (!target || target->ownerDocument != this) {
        return {};
    }
    return admitXLinkObjectLocked(pin, std::move(target));
}

std::unique_ptr<Document::XLinkObjectRead> Document::readAttachedXLinkObject(
    const Internal::RecomputeObjectAttachment& attachment, const DocumentObject* expected)
{
    // A local document may be initialized before it starts an execution lane.
    auto gate = attachment.ownerDocument == this ? collaborationService().lifetimeGate()
                                                 : attachment.lifetimeGate.lock();
    auto pin = DocumentCollaborationService::LifecyclePin::acquireForXLink(
        std::move(gate), std::optional{attachment.ownerDocument});
    auto* document = pin->document();
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    document->requireReadableXLinkObjectsLocked();
    auto target = Internal::resolveRecomputeAttachmentLocked(attachment, *document, expected);
    if (!target) {
        return {};
    }
    return document->admitXLinkObjectLocked(pin, std::move(target));
}

std::unique_ptr<Document::XLinkObjectRead> Document::admitXLinkObjectLocked(
    const std::shared_ptr<void>& pin, std::shared_ptr<Internal::RecomputeBacklinkTarget> target)
{
    if (!Internal::isReadableXLinkAttachmentLocked(target.get())) {
        throw Base::RuntimeError("Linked object is being removed");
    }
    return std::make_unique<XLinkObjectRead>(*this, pin, std::move(target));
}

std::unique_ptr<Document::XLinkObjectRead>
Document::readAttachedObject(const DocumentObject* object)
{
    const auto attachment = Internal::recomputeObjectAttachment(object);
    return attachment ? readAttachedObject(*attachment, object) : nullptr;
}

std::unique_ptr<Document::XLinkObjectRead>
Document::readAttachedObject(const Internal::RecomputeObjectAttachment& attachment,
                             const DocumentObject* expected)
{
    auto pin = std::make_shared<DocumentCollaborationService::LifecyclePin>(
        attachment.lifetimeGate.lock());
    auto* document = pin->document();
    if (!document || document != attachment.ownerDocument) {
        return {};
    }
    std::lock_guard lock(Internal::recomputeBacklinkMutex());
    auto target = Internal::lockRecomputeBindingLocked(attachment.target, attachment.incarnation);
    if (!Internal::isReadableXLinkAttachmentLocked(target.get())
        || target->ownerDocument != document || (expected && target->object != expected)
        || document->d->clearingXLinkObjects) {
        return {};
    }
    return std::make_unique<XLinkObjectRead>(*document, std::move(pin), std::move(target));
}

std::vector<DocumentObject*>
Document::copyObject(const std::vector<DocumentObject*>& objs, bool recursive, bool returnAll)
{
    std::vector<DocumentObject*> deps;
    if (!recursive) {
        deps = objs;
    }
    else {
        deps = getDependencyList(objs, DepNoXLinked | DepSort);
    }

    if (!testStatus(TempDoc) && !isSaved() && PropertyXLink::hasXLink(deps)) {
        throw Base::RuntimeError(
            "Document must be saved at least once before link to external objects");
    }

    MergeDocuments md(this);
    // if not copying recursively then suppress possible warnings
    md.setVerbose(recursive);

    unsigned int memsize = 1000;  // ~ for the meta-information
    for (auto it : deps) {
        memsize += it->getMemSize();
    }

    // if less than ~10 MB
    bool use_buffer = (memsize < 0xA00000);
    std::string res;
    try {
        res.reserve(memsize);
    }
    catch (const std::bad_alloc&) {
        use_buffer = false;
    }

    std::vector<DocumentObject*> imported;
    if (use_buffer) {
        Base::StringOStreambuf obuf(res);
        std::ostream ostr(&obuf);
        exportObjects(deps, ostr);

        Base::StringIStreambuf ibuf(res);
        std::istream istr(nullptr);
        istr.rdbuf(&ibuf);
        imported = md.importObjects(istr);
    }
    else {
        static Base::FileInfo fi(Application::getTempFileName());
        Base::ofstream ostr(fi, std::ios::out | std::ios::binary);
        exportObjects(deps, ostr);
        ostr.close();

        Base::ifstream istr(fi, std::ios::in | std::ios::binary);
        imported = md.importObjects(istr);
    }

    if (returnAll || imported.size() != deps.size()) {
        return imported;
    }

    std::unordered_map<DocumentObject*, size_t> indices;
    size_t i = 0;
    for (auto o : deps) {
        indices[o] = i++;
    }
    std::vector<DocumentObject*> result;
    result.reserve(objs.size());
    for (auto o : objs) {
        result.push_back(imported[indices[o]]);
    }
    return result;
}

std::vector<DocumentObject*>
Document::importLinks(const std::vector<DocumentObject*>& objs)
{
    std::set<DocumentObject*> links;
    getLinksTo(links, nullptr, GetLinkExternal, 0, objs);

    std::vector<DocumentObject*> vecObjs;
    vecObjs.insert(vecObjs.end(), links.begin(), links.end());
    std::vector<DocumentObject*> depObjs = getDependencyList(vecObjs);
    if (depObjs.empty()) {
        FC_ERR("nothing to import");
        return depObjs;
    }

    for (auto it = depObjs.begin(); it != depObjs.end();) {
        auto obj = *it;
        if (obj->getDocument() == this) {
            it = depObjs.erase(it);
            continue;
        }
        ++it;
        if (obj->testStatus(PartialObject)) {
            throw Base::RuntimeError(
                "Cannot import partial loaded object. Please reload the current document");
        }
    }

    Base::FileInfo fi(Application::getTempFileName());
    {
        // save stuff to temp file
        Base::ofstream str(fi, std::ios::out | std::ios::binary);
        MergeDocuments mimeView(this);
        exportObjects(depObjs, str);
        str.close();
    }
    Base::ifstream str(fi, std::ios::in | std::ios::binary);
    MergeDocuments mimeView(this);
    depObjs = mimeView.importObjects(str);
    str.close();
    fi.deleteFile();

    const auto& nameMap = mimeView.getNameMap();

    // First, find all link type properties that needs to be changed
    std::map<Property*, std::unique_ptr<Property>> propMap;
    std::vector<Property*> propList;
    for (auto obj : links) {
        propList.clear();
        obj->getPropertyList(propList);
        for (auto prop : propList) {
            auto linkProp = freecad_cast<PropertyLinkBase*>(prop);
            if (linkProp && !prop->testStatus(Property::Immutable) && !obj->isReadOnly(prop)) {
                auto copy = linkProp->CopyOnImportExternal(nameMap);
                if (copy) {
                    propMap[linkProp].reset(copy);
                }
            }
        }
    }

    // Then change them in one go. Note that we don't make change in previous
    // loop, because a changed link property may break other depending link
    // properties, e.g. a link sub referring to some sub object of an xlink, If
    // that sub object is imported with a different name, and xlink is changed
    // before this link sub, it will break.
    for (auto& v : propMap) {
        v.first->Paste(*v.second);
    }

    return depObjs;
}

DocumentObject* Document::moveObject(DocumentObject* obj, const bool recursive)
{
    if (!obj) {
        return nullptr;
    }
    Document* that = obj->getDocument();
    if (that == this) {
        return nullptr;  // nothing todo
    }

    std::vector<DocumentObject*> deps;
    if (recursive) {
        deps = getDependencyList({obj}, DepNoXLinked | DepSort);
    }
    else {
        deps.push_back(obj);
    }

    const auto objs = copyObject(deps, false);
    if (objs.empty()) {
        return nullptr;
    }
    // Some object may delete its children if deleted, so we collect the IDs
    // or all depending objects for safety reason.
    std::vector<int> ids;
    ids.reserve(deps.size());
    for (const auto o : deps) {
        ids.push_back(static_cast<int>(o->getID()));
    }

    // We only remove object if it is the moving object or it has no
    // depending objects, i.e. an empty inList, which is why we need to
    // iterate the depending list backwards.
    for (auto iter = ids.rbegin(); iter != ids.rend(); ++iter) {
        const auto o = that->getObjectByID(*iter);
        if (!o) {
            continue;
        }
        if (iter == ids.rbegin() || !o->hasInList()) {
            that->removeObject(o->getNameInDocument());
        }
    }
    return objs.back();
}

DocumentObject* Document::getActiveObject() const
{
    return d->activeObject;
}

DocumentObject* Document::getObject(const char* Name) const
{
    const auto pos = d->objectMap.find(Name);

    return pos != d->objectMap.end() ?pos->second:nullptr;
}

DocumentObject* Document::getObjectByID(const long id) const
{
    const auto it = d->objectIdMap.find(id);

    return it != d->objectIdMap.end() ?it->second:nullptr;
}


// Note: This method is only used in Tree.cpp slotChangeObject(), see explanation there
bool Document::isIn(const DocumentObject* pFeat) const
{
    for (const auto& [key, object] : d->objectMap) {
        if (object == pFeat) {
            return true;
        }
    }

    return false;
}

const char* Document::getObjectName(const DocumentObject* pFeat) const
{
    for (const auto& [key, object] : d->objectMap) {
        if (object == pFeat) {
            return key.c_str();
        }
    }

    return nullptr;
}

std::string Document::getUniqueObjectName(std::string_view proposedName) const
{
    if (proposedName.empty()) {
        return {};
    }
    std::string cleanName = Base::Tools::getIdentifier(proposedName);

    if (!d->objectNameManager.containsName(cleanName)) {
        // Not in use yet, name is OK
        return cleanName;
    }
    return d->objectNameManager.makeUniqueName(cleanName, 3);
}

bool Document::haveSameBaseName(std::string_view name, std::string_view label)
{
    // Both Labels and Names use the same decomposition rules for names,
    // i.e. the default one supplied by UniqueNameManager, so we can use either
    // of the name managers to do this test.
    return d->objectNameManager.haveSameBaseName(name, label);
}

std::string Document::getStandardObjectLabel(const char* modelName, int digitCount) const
{
    return d->objectLabelManager.makeUniqueName(modelName, digitCount);
}

std::vector<DocumentObject*> Document::getDependingObjects() const
{
    return getDependencyList(d->objectArray);
}

const std::vector<DocumentObject*>& Document::getObjects() const
{
    return d->objectArray;
}

std::vector<DocumentObject*> Document::getObjectsOfType(const Base::Type& typeId) const
{
    std::vector<DocumentObject*> Objects;
    for (auto it : d->objectArray) {
        if (it->isDerivedFrom(typeId)) {
            Objects.push_back(it);
        }
    }
    return Objects;
}

std::vector<DocumentObject*> Document::getObjectsOfType(const std::vector<Base::Type>& types) const
{
    std::vector<DocumentObject*> Objects;
    for (auto it : d->objectArray) {
        for (auto& typeId : types) {
            if (it->isDerivedFrom(typeId)) {
                Objects.push_back(it);
                break; // Prevent adding several times the same object.
            }
        }
    }
    return Objects;
}

std::vector<DocumentObject*> Document::getObjectsWithExtension(const Base::Type& typeId,
                                                               const bool derived) const
{

    std::vector<DocumentObject*> Objects;
    for (auto it : d->objectArray) {
        if (it->hasExtension(typeId, derived)) {
            Objects.push_back(it);
        }
    }
    return Objects;
}


std::vector<DocumentObject*>
Document::findObjects(const Base::Type& typeId, const char* objname, const char* label) const
{
    boost::cmatch what;
    boost::regex rx_name;
    boost::regex rx_label;

    if (objname) {
        rx_name.set_expression(objname);
    }

    if (label) {
        rx_label.set_expression(label);
    }

    std::vector<DocumentObject*> Objects;
    DocumentObject* found = nullptr;
    for (const auto it : d->objectArray) {
        if (it->isDerivedFrom(typeId)) {
            found = it;

            if (!rx_name.empty() && !boost::regex_search(it->getNameInDocument(), what, rx_name)) {
                found = nullptr;
            }

            if (!rx_label.empty() && !boost::regex_search(it->Label.getValue(), what, rx_label)) {
                found = nullptr;
            }

            if (found) {
                Objects.push_back(found);
            }
        }
    }
    return Objects;
}

int Document::countObjectsOfType(const Base::Type& typeId) const
{
    return std::count_if(d->objectMap.begin(), d->objectMap.end(), [&](const auto& it) {
        return it.second->isDerivedFrom(typeId);
    });
}

int Document::countObjectsOfType(const char* typeName) const
{
    const Base::Type type = Base::Type::fromName(typeName);
    return type.isBad() ? 0 : countObjectsOfType(type);
}

PyObject* Document::getPyObject()
{
    return Py::new_reference_to(d->DocumentPythonObject);
}

std::vector<DocumentObject*> Document::getRootObjects() const
{
    std::vector<DocumentObject*> ret;

    for (auto objectIt : d->objectArray) {
        if (!objectIt->hasInList()) {
            ret.push_back(objectIt);
        }
    }

    return ret;
}

std::vector<DocumentObject*> Document::getRootObjectsIgnoreLinks() const
{
    std::vector<DocumentObject*> ret;

    for (const auto& object : d->objectArray) {
        if (object->hasOnlyLinkInList()) {
            ret.push_back(object);
        }
    }

    return ret;
}

void Document::visitRootObjects(
    bool ignoreLinks, const std::function<void(const std::vector<DocumentObject*>&)>& visitor) const
{
    auto& document = *const_cast<Document*>(this);
    auto pin = propertyLinkPinLifetimeGate(propertyLinkLifetimeGate(document.collaborationService()).lock());
    if (!pin) {
        throw Base::RuntimeError("Root search document is closing");
    }
    std::vector<DocumentObject*> roots;
    std::vector<std::unique_ptr<XLinkObjectRead>> admitted;
    {
        ModelReadScope read(document, "Root search document is busy. Retry when its edit finishes.");
        const auto candidates = ignoreLinks ? getRootObjectsIgnoreLinks() : getRootObjects();
        roots.reserve(candidates.size());
        admitted.reserve(candidates.size());
        for (auto* object : candidates) {
            if (auto objectRead = readAttachedObject(object)) {
                roots.push_back(object);
                admitted.push_back(std::move(objectRead));
            }
        }
    }
    visitor(roots);
}

void DocumentP::findAllPathsAt(const std::vector<Node>& all_nodes,
                               const size_t id,
                               std::vector<Path>& all_paths,
                               Path tmp)
{
    if (std::ranges::find(tmp, id) != tmp.end()) {
        tmp.push_back(id);
        all_paths.push_back(std::move(tmp));
        return;  // a cycle
    }

    tmp.push_back(id);
    if (all_nodes[id].empty()) {
        all_paths.push_back(std::move(tmp));
        return;
    }

    for (size_t i = 0; i < all_nodes[id].size(); i++) {
        const Path& tmp2(tmp);
        findAllPathsAt(all_nodes, all_nodes[id][i], all_paths, tmp2);
    }
}

std::vector<std::list<DocumentObject*>>
Document::getPathsByOutList(const DocumentObject* from, const DocumentObject* to) const
{
    std::map<const DocumentObject*, size_t> indexMap;
    for (size_t i = 0; i < d->objectArray.size(); ++i) {
        indexMap[d->objectArray[i]] = i;
    }

    std::vector<Node> all_nodes(d->objectArray.size());
    for (size_t i = 0; i < d->objectArray.size(); ++i) {
        const DocumentObject* obj = d->objectArray[i];
        std::vector<DocumentObject*> outList = obj->getOutList();
        for (const auto it : outList) {
            all_nodes[i].push_back(indexMap[it]);
        }
    }

    std::vector<std::list<DocumentObject*>> array;
    if (from == to) {
        return array;
    }

    size_t index_from = indexMap[from];
    size_t index_to = indexMap[to];
    std::vector<Path> all_paths;
    DocumentP::findAllPathsAt(all_nodes, index_from, all_paths, Path());

    for (const Path& it : all_paths) {
        auto jt = std::ranges::find(it, index_to);
        if (jt != it.end()) {
            array.push_back({});
            auto& path = array.back();
            for (auto kt = it.begin(); kt != jt; ++kt) {
                path.push_back(d->objectArray[*kt]);
            }

            path.push_back(d->objectArray[*jt]);
        }
    }

    // remove duplicates
    std::sort(array.begin(), array.end());
    array.erase(std::unique(array.begin(), array.end()), array.end());

    return array;
}

bool Document::mustExecute() const
{
    return mustExecuteWithAdmission({});
}

bool Document::recomputeDependencyGraphTouched() const
{
    RecomputeDependencyRead read(*this);
    try {
        return mustExecuteWithAdmission(
            [&read](const DocumentObject* object) { return read.admit(object); });
    }
    catch (const RecomputeDependencyRead::Unavailable&) {
        // A source that cannot be inspected cannot establish a clean graph.
        return true;
    }
}

bool Document::mustExecuteWithAdmission(
    const std::function<bool(const DocumentObject*)>& admit) const
{
    if (PropertyXLink::hasXLink(this)) {
        bool touched = false;
        buildDependencyList(d->objectArray, 0, nullptr, nullptr, nullptr, &touched, admit);
        return touched;
    }

    for (const auto It : d->objectArray) {
        if (It->isTouched() || It->mustExecute() == 1) {
            return true;
        }
    }
    return false;
}

// Native object relabeling may rewrite properties in saved dependent documents.
// Enlist those effects, rather than granting extension code transaction control.
namespace App::Internal
{
namespace
{
thread_local PreparedLabelReferenceUpdates* activeLabelReferenceUpdates = nullptr;
thread_local bool groupedReplayEnabled = true;
std::atomic<void (*)(Document*, const char*)> historyMemberHook {nullptr};
// The cleanup context stays file-local so the private header does not need a
// new declaration for it; only member functions of this class read it.
thread_local const void* activeCleanupContext {nullptr};
thread_local const void* cleanupContextOverride {nullptr};
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
std::atomic<void (*)(int) noexcept> retiredRedoDeleteHook {nullptr};
#endif

void deleteRetiredRedo(Transaction* transaction) noexcept
{
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    if (const auto hook = retiredRedoDeleteHook.load(std::memory_order_acquire)) {
        hook(transaction->getID());
    }
#endif
    delete transaction;
}
}

std::atomic<void (*)(Document&)> PreparedLabelReferenceUpdates::finalizationTestHook {nullptr};
std::atomic<void (*)()> PreparedLabelReferenceUpdates::rewriteTestHook {nullptr};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
void setHistoryMemberHookForTesting(void (*hook)(Document*, const char*))
{
    historyMemberHook.store(hook);
}

void setRetiredRedoDeleteHookForTesting(void (*hook)(int) noexcept)
{
    retiredRedoDeleteHook.store(hook, std::memory_order_release);
}
#endif

struct PreparedLabelReferenceUpdates::State
{
    struct Participant
    {
        explicit Participant(Document& document)
            : document(document), gate(document.collaborationService().lifetimeGate()),
              pin(gate), lock(document.collaborationCommitMutex(), std::try_to_lock)
        {}
        Document& document;
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
        DocumentCollaborationService::LifecyclePin pin;
        std::unique_lock<std::recursive_mutex> lock;
        bool suppressed {false};
        bool barrier {false};
        bool committed {false};
        std::optional<DocumentRevisionPublicationReservation> reservation;
        std::vector<DocumentRevisionObservation> published;
    };
    // A document admitted from its retained lifetime gate before any foreign
    // member state is read. The pin keeps it alive; the try-lock keeps its
    // history mutation serialized. Both are released only after settlement.
    struct HistoryAdmission
    {
        explicit HistoryAdmission(std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate)
            : gate(std::move(gate)), pin(this->gate)
        {
            if (auto* admitted = pin.document()) {
                document = admitted;
                lock = std::unique_lock<std::recursive_mutex>(
                    admitted->collaborationCommitMutex(), std::try_to_lock);
            }
        }
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
        DocumentCollaborationService::LifecyclePin pin;
        Document* document {nullptr};
        std::unique_lock<std::recursive_mutex> lock;
    };
    Document& source;
    bool retainUndoHistory;
    bool localUpdates {false};
    bool failed {false};
    std::vector<std::unique_ptr<Participant>> participants;
    // Admit all branches whose redo can be retired before changing the model.
    std::vector<std::unique_ptr<HistoryAdmission>> historyAdmissions;
    struct Membership
    {
        Document* document;
        int id;
        decltype(DocumentP::historyGroups)::node_type previous;
    };
    struct Admission
    {
        Document* document {nullptr};
        bool inserted {false};
    };
    std::vector<Membership> memberships;
    std::list<Transaction*> retiredRedos;
    bool finished {false};
    // Admit one history member from its retained lifetime gate before any of
    // its state is read. A strict caller refuses a sealed, vanished or
    // identity-mismatched member; the redo walk treats those as a missing
    // member so a surviving group replay refuses it later. A busy
    // serialization always refuses before any history change.
    Admission admitHistoryMember(
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate,
        const DocumentRevisionIdentityBinding* expected,
        bool isSource,
        bool strict);
    void admitRedoHistory(Document& document);
};

PreparedLabelReferenceUpdates::PreparedLabelReferenceUpdates(Document& source,
                                                           bool retainUndoHistory)
    : state(std::make_unique<State>(State {source, retainUndoHistory, false, false, {}, {}, {}, {}}))
{
    if (activeLabelReferenceUpdates) {
        throw Base::RuntimeError("prepared label reference context is already active");
    }
    activeLabelReferenceUpdates = this;
    activeCleanupContext = state.get();
}

PreparedLabelReferenceUpdates::ReplayMode::ReplayMode(bool grouped) noexcept
    : previous(std::exchange(groupedReplayEnabled, grouped))
{}

PreparedLabelReferenceUpdates::ReplayMode::~ReplayMode()
{
    groupedReplayEnabled = previous;
}

PreparedLabelReferenceUpdates::~PreparedLabelReferenceUpdates()
{
    rollback();
    finish(false);
    for (auto* transaction : state->retiredRedos) { deleteRetiredRedo(transaction); }
    activeCleanupContext = nullptr;
    activeLabelReferenceUpdates = nullptr;
}

void PreparedLabelReferenceUpdates::admit(Document& source, Property& property)
{
    auto* context = activeLabelReferenceUpdates;
    auto* dependent = documentFromPropertyContainer(property.getContainer());
    if (!context || &context->state->source != &source || !dependent) {
        return;
    }
    auto& state = *context->state;
    if (dependent == &source) {
        state.localUpdates = true;
        return;
    }
    auto found = std::find_if(state.participants.begin(), state.participants.end(),
                             [&](const auto& entry) { return &entry->document == dependent; });
    if (found == state.participants.end()) {
        auto entry = std::make_unique<State::Participant>(*dependent);
        // Preserve the original short-circuit order: each predicate may inspect
        // mutable state and must only be evaluated if earlier admission succeeded.
        const char* reason = nullptr;
        if (!entry->pin) {
            reason = "lifetime pin unavailable";
        }
        else if (!entry->lock.owns_lock()) {
            reason = "commit admission unavailable";
        }
        else if (dependent->collaborationIdentity().state != DocumentLifecycleState::Live) {
            reason = "document lifecycle is not live";
        }
        else if (dependent->collaborationCommitPoisoned()) {
            reason = "commit is poisoned";
        }
        else if (dependent->collaborationStableReadBlocked()) {
            reason = "stable read blocked or mustExecute";
        }
        else if (dependent->collaborationLifecycleMutationBlocked()) {
            reason = "lifecycle mutation blocked";
        }
        else if (dependent->recomputeCoordinator().hasPendingWork()) {
            reason = "pending recompute work";
        }
        else if (dependent->testStatus(Document::Restoring)) {
            reason = "document is restoring";
        }
        if (reason) {
            throw Base::RuntimeError("cannot update label references: dependent document '"
                                     + std::string(dependent->getName())
                                     + "' has active work; retry after it ends (" + reason + ")");
        }
        state.participants.push_back(std::move(entry));
    }
}

void PreparedLabelReferenceUpdates::noteMutation(Document& document)
{
    if (!document.d->rollback && !document.d->undoing
        && !document.testStatus(Document::Restoring)) {
        document.d->collaborationHistoryChanged = true;
        if (!document.d->collaborationCommitNotificationBarrier
            && !historyReplayActive && !document.testStatus(Document::Recomputing)
            && !document.testStatus(Document::Importing)
            && std::ranges::any_of(document.mRedoTransactions, [&](const auto* transaction) {
                return document.d->historyGroups.contains(transaction->getID());
            }) && !presentationRefreshOnCallingThread()) {
            // Ordinary unbooked native edits retain their legacy history
            // semantics. An explicitly recorded group cannot branch locally.
            // Idle GUI material/visibility reflection is derived replay.
            invalidateRedos(document);
        }
    }
}

bool PreparedLabelReferenceUpdates::hasUnrestoredChanges(const Document& document) noexcept
{
    // The snapshot belongs only to this active boundary, not to a subsequent
    // observer's history operation or the context destructor's repeated finish.
    if (!document.d->collaborationCommitNotificationBarrier) { return false; }
    const auto& tokens = document.d->fileChangeTokens;
    return document.d->collaborationUnrecordedDocumentChange
        || document.d->collaborationBoundaryStickyTokens
            != std::array<std::uint64_t, 3> {tokens.model.sticky,
                                             tokens.appearance.sticky,
                                             tokens.compatibility.sticky};
}

void PreparedLabelReferenceUpdates::clearRedos(Document& document,
                                               std::list<Transaction*>* deferred) noexcept
{
    const auto* admissions = static_cast<const State*>(
        cleanupContextOverride ? cleanupContextOverride : activeCleanupContext);
    // Detach first: recursive group invalidation may come back to this member.
    // No allocations or public transaction callbacks after durable commitment,
    // so the recursion carries the admission context rather than acquiring a
    // fresh pin.
    const auto clearOne = [&](auto&& self, Document& current) noexcept -> void {
        std::list<Transaction*> retired;
        {
            std::lock_guard<std::mutex> historyLock(current.d->transactionHistoryMutex);
            retired.splice(retired.end(), current.mRedoTransactions);
            retired.splice(retired.end(), current.d->collaborationParkedRedos);
            current.mRedoMap.clear();
            current.d->collaborationParkedRedoMap.clear();
        }
        // Resolve a foreign member only through the admission this thread
        // already owns. The weak handle never dereferences a stale address: a
        // member whose gate expired or was sealed is left alone, and its
        // surviving group replay is refused as incomplete instead of touching
        // freed state. A member whose admission lock is no longer owned
        // (post-settlement barrier) is also left for the same reason.
        const auto admittedPeer = [&](const std::weak_ptr<Internal::CollaborationServiceLifetimeGate>& lifetime,
                                      const DocumentRevisionIdentityBinding& identity) -> Document* {
            const auto gate = lifetime.lock();
            if (!gate || !admissions) { return nullptr; }
            const auto matches = [&](const std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& entryGate,
                                     Document* document,
                                     bool ownsLock) {
                return entryGate == gate && ownsLock
                    && document->collaborationRevisions().documentIdentity() == identity;
            };
            for (const auto& entry : admissions->historyAdmissions) {
                if (matches(entry->gate, entry->document, entry->lock.owns_lock())) {
                    return entry->document;
                }
            }
            return nullptr;
        };
        for (auto* transaction : retired) {
            const int id = transaction->getID();
            const auto found = current.d->historyGroups.find(id);
            if (found != current.d->historyGroups.end()) {
                const auto group = found->second;
                for (const auto& member : *group) {
                    if (member.document == &current) { continue; }
                    auto* peer = admittedPeer(member.lifetime, member.identity);
                    if (!peer) { continue; }
                    if (const auto hook = historyMemberHook.load()) {
                        hook(member.document, "clear");
                    }
                    self(self, *peer);
                }
            }
            current.discardTransactionFileState(id);
            if (!deferred) { deleteRetiredRedo(transaction); }
        }
        if (deferred) { deferred->splice(deferred->end(), retired); }
    };
    clearOne(clearOne, document);
}

auto PreparedLabelReferenceUpdates::State::admitHistoryMember(
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate,
    const DocumentRevisionIdentityBinding* expected,
    bool isSource,
    bool strict) -> Admission
{
    Admission admission;
    for (const auto& entry : historyAdmissions) {
        if (entry->gate != gate) { continue; }
        if (!entry->lock.owns_lock()) {
            throw Base::RuntimeError("grouped history membership is busy; retry");
        }
        admission.document = entry->document;
        return admission;
    }
    auto entry = std::make_unique<HistoryAdmission>(std::move(gate));
    Document* document = entry->document;
    if (!entry->pin || !document) {
        // Sealed for close or already destroyed: no dereference, and the
        // surviving group replay refuses the now-incomplete membership.
        if (strict) {
            throw Base::RuntimeError("incomplete grouped history membership");
        }
        return admission;
    }
    if (!entry->lock.owns_lock()) {
        throw Base::RuntimeError("grouped history membership is busy; retry");
    }
    if (expected
        && document->collaborationRevisions().documentIdentity() != *expected) {
        // A reused address or reopened epoch is not this group member.
        if (strict) {
            throw Base::RuntimeError("incomplete grouped history membership");
        }
        return admission;
    }
    if (document->collaborationIdentity().state != DocumentLifecycleState::Live
        || (!isSource && (document->hasPendingTransaction()
            || document->collaborationLifecycleMutationBlocked()
            || document->recomputeCoordinator().hasPendingWork()))) {
        throw Base::RuntimeError("grouped history admission is busy; retry");
    }
    admission.document = document;
    admission.inserted = true;
    historyAdmissions.push_back(std::move(entry));
    return admission;
}

void PreparedLabelReferenceUpdates::State::admitRedoHistory(Document& document)
{
    std::function<void(Document&)> scan;
    std::function<bool(std::shared_ptr<Internal::CollaborationServiceLifetimeGate>,
                       const DocumentRevisionIdentityBinding*,
                       bool)> admit;
    admit = [&](std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate,
                const DocumentRevisionIdentityBinding* expected,
                bool isSource) -> bool {
        const auto admission = admitHistoryMember(std::move(gate), expected, isSource, false);
        if (admission.document && admission.inserted) {
            scan(*admission.document);
        }
        return admission.document != nullptr;
    };
    scan = [&](Document& current) {
        const auto scanTransactions = [&](const auto& transactions) {
            for (auto* transaction : transactions) {
                const auto found = current.d->historyGroups.find(transaction->getID());
                if (found == current.d->historyGroups.end()) { continue; }
                for (const auto& member : *found->second) {
                    if (member.document == &current) { continue; }
                    auto gate = member.lifetime.lock();
                    if (!gate) { continue; }
                    if (admit(gate, &member.identity, false)) {
                        if (const auto hook = historyMemberHook.load()) {
                            hook(member.document, "admit");
                        }
                    }
                }
            }
        };
        scanTransactions(current.mRedoTransactions);
        scanTransactions(current.d->collaborationParkedRedos);
    };
    admit(document.collaborationService().lifetimeGate(), nullptr, true);
}

void PreparedLabelReferenceUpdates::invalidateRedos(Document& document)
{
    if (document.mRedoTransactions.empty() && document.d->collaborationParkedRedos.empty()) {
        return;
    }
    if (!GetApplication().getDocumentName(&document)) {
        // Teardown has already sealed this document's service admission.
        // Its local redo is retired without touching an unadmitted peer; any
        // replay involving this missing member will be refused.
        clearRedos(document, nullptr);
    }
    else if (auto* context = activeLabelReferenceUpdates) {
        // Keep all redo transactions alive until this prepared context has
        // finished and its admitted participants have settled.
        context->state->admitRedoHistory(document);
        clearRedos(document, &context->state->retiredRedos);
    }
    else {
        State admission {document, true, false, false, {}, {}, {}, {}};
        admission.admitRedoHistory(document);
        cleanupContextOverride = &admission;
        clearRedos(document, nullptr);
        cleanupContextOverride = nullptr;
    }
}

void PreparedLabelReferenceUpdates::preserveRedo(Document& document)
{
    if (auto* context = activeLabelReferenceUpdates) {
        context->state->admitRedoHistory(document);
    }
    if (!document.d->collaborationRedoHistoryParked) {
        std::lock_guard<std::mutex> historyLock(document.d->transactionHistoryMutex);
        document.d->collaborationParkedRedos.splice(
            document.d->collaborationParkedRedos.end(), document.mRedoTransactions);
        document.d->collaborationParkedRedoMap.swap(document.mRedoMap);
        document.d->collaborationRedoHistoryParked = true;
    }
}

void PreparedLabelReferenceUpdates::activate(Document& source)
{
    auto* context = activeLabelReferenceUpdates;
    if (!context || &context->state->source != &source) {
        return;
    }
    auto& state = *context->state;
    for (auto& entry : state.participants) {
        auto& participant = *entry;
        auto* dependent = &participant.document;
        if (participant.barrier) {
            continue;
        }
        dependent->beginCollaborationCommitNotificationBarrier();
        participant.barrier = true;
        participant.suppressed = dependent->collaborationRevisionPublicationSuppressed();
        dependent->setCollaborationRevisionPublicationSuppressed(true);
        LabelReferenceMutationTarget target(source, *dependent);
        Base::FlagToggler<bool> grant(dependent->d->collaborationTransactionControlGranted, false);
        const int transactionId = source.d->nestedCommitParked && source.d->parkedNestedTransaction
            ? source.d->parkedNestedTransaction->getID() : source.getTransactionID(true);
        if (state.retainUndoHistory) {
            preserveRedo(*dependent);
        }
        if (!dependent->_openTransaction("Update object label references", transactionId, true)) {
            throw Base::RuntimeError("dependent refused label reference transaction");
        }
    }
}

void PreparedLabelReferenceUpdates::failed(Document& source) noexcept
{
    if (activeLabelReferenceUpdates && &activeLabelReferenceUpdates->state->source == &source) {
        activeLabelReferenceUpdates->state->failed = true;
    }
}

bool PreparedLabelReferenceUpdates::failed() const noexcept
{
    return state->failed;
}

bool PreparedLabelReferenceUpdates::apply(Document& source, Property& property,
                                         const Property& value)
{
    auto* context = activeLabelReferenceUpdates;
    auto* dependent = documentFromPropertyContainer(property.getContainer());
    if (!context || &context->state->source != &source || !dependent || dependent == &source) {
        return false;
    }
    // Admission was completed for the entire rewrite set before the Label changed.
    // Observers are deferred by the participant barrier. The process target
    // remains bound and rejects writes back into the source or a third document.
    LabelReferenceMutationTarget target(source, *dependent);
    if (const auto hook = rewriteTestHook.load()) {
        hook();
    }
    property.Paste(value);
    return true;
}

bool PreparedLabelReferenceUpdates::hasLocalUpdates() const noexcept
{
    return state->localUpdates;
}

void PreparedLabelReferenceUpdates::prepare()
{
    if (state->failed) {
        throw Base::RuntimeError("Label reference update failed");
    }
    if (state->retainUndoHistory && !state->participants.empty()) {
        auto& source = state->source;
        const int id = source.d->nestedCommitParked && source.d->parkedNestedTransaction
            ? source.d->parkedNestedTransaction->getID() : source.getTransactionID(true);
        auto group = std::make_shared<DocumentP::HistoryGroup>();
        if (const auto old = source.d->historyGroups.find(id); old != source.d->historyGroups.end()) {
            *group = *old->second;
        }
        const auto append = [&](Document& document) {
            const auto identity = document.collaborationRevisions().documentIdentity().value();
            if (!std::ranges::any_of(*group, [&](const auto& member) {
                    return member.identity == identity;
                })) {
                group->push_back(
                    {&document, identity, document.collaborationService().lifetimeGate()});
            }
        };
        append(source);
        for (auto& entry : state->participants) { append(entry->document); }
        state->memberships.reserve(group->size());
        for (const auto& member : *group) {
            const auto admission = state->admitHistoryMember(
                member.lifetime.lock(),
                &member.identity,
                member.document == &source,
                true);
            Document* document = admission.document;
            if (const auto hook = historyMemberHook.load()) { hook(member.document, "prepare"); }
            auto previous = document->d->historyGroups.extract(id);
            state->memberships.push_back({document, id, std::move(previous)});
            document->d->historyGroups.emplace(id, group);
        }
    }
    for (auto& entry : state->participants) {
        auto& document = entry->document;
        LabelReferenceMutationTarget target(state->source, document);
        document.prepareCollaborationCommitFinalization();
        CollaborationRevisionMutationGrant grant(document.collaborationRevisions());
        entry->reservation.emplace(document.collaborationRevisions().reservePublication(
            {}, {{DocumentRevisionKey::unknownModelMutation(), std::nullopt}}));
        if (!entry->reservation->ready()) {
            throw Base::RuntimeError("dependent label reference publication was refused");
        }
    }
}

void PreparedLabelReferenceUpdates::commit()
{
    for (auto& entry : state->participants) {
        auto& document = entry->document;
        LabelReferenceMutationTarget target(state->source, document);
        if (!document.commitCollaborationCommitTransaction(state->retainUndoHistory)) {
            throw Base::RuntimeError("dependent label reference commit was refused");
        }
        entry->committed = true;
        if (!entry->reservation->commitPrepared(entry->published)) {
            document.poisonCollaborationCommit("dependent label reference publication failed");
            throw Base::RuntimeError("dependent label reference publication failed");
        }
        entry->reservation.reset();
    }
}

bool PreparedLabelReferenceUpdates::rollback() noexcept
{
    bool restored = true;
    for (auto& entry : state->participants) {
        if (!entry->barrier || entry->committed) {
            continue;
        }
        try {
            LabelReferenceMutationTarget target(state->source, entry->document);
            entry->reservation.reset();
            const auto result = entry->document.rollbackCollaborationTransaction();
            if (!result.restored) {
                entry->document.poisonCollaborationCommit(result.diagnostic.data());
                restored = false;
            }
        }
        catch (...) {
            entry->document.poisonCollaborationCommit("label reference rollback failed");
            restored = false;
        }
    }
    return restored;
}

void PreparedLabelReferenceUpdates::finish(bool committed) noexcept
{
    // The destructor repeats finish(false). It must not inspect a subsequent
    // observer's new boundary in an already-released participant.
    if (std::exchange(state->finished, true)) { return; }
    if (activeLabelReferenceUpdates == this) {
        activeLabelReferenceUpdates = nullptr;
    }
    if (!committed) {
        for (auto& membership : state->memberships) {
            membership.document->d->historyGroups.erase(membership.id);
            if (!membership.previous.empty()) {
                // Rollback may have erased the replacement slot. Restore the
                // preallocated node, including nested membership, without allocation.
                membership.document->d->historyGroups.insert(std::move(membership.previous));
            }
        }
    }
    state->memberships.clear();
    const bool unrestored = hasUnrestoredChanges(state->source)
        || std::ranges::any_of(state->participants, [](const auto& entry) {
            return hasUnrestoredChanges(entry->document);
        });
    if (unrestored || (committed && state->retainUndoHistory
        && (state->source.d->collaborationHistoryChanged
            || std::ranges::any_of(state->participants, [](const auto& entry) {
                return entry->document.d->collaborationHistoryChanged;
            })))) {
        // Settle the entire branch while admission locks still cover every
        // affected member, before any observer can dispatch new work.
        clearRedos(state->source, &state->retiredRedos);
        for (auto& entry : state->participants) {
            clearRedos(entry->document, &state->retiredRedos);
        }
    }
    for (auto& entry : state->historyAdmissions) {
        if (entry->lock.owns_lock()) { entry->lock.unlock(); }
    }
    // A stable observer may synchronously dispatch new work to a dependent's
    // lane. Release all participant locks before replay; the barriers refuse
    // premature admission and the lifecycle pins keep the documents alive.
    for (auto& entry : state->participants) {
        if (entry->barrier) {
            entry->document.setCollaborationRevisionPublicationSuppressed(entry->suppressed);
        }
        if (entry->lock.owns_lock()) {
            entry->lock.unlock();
        }
    }
    for (auto& entry : state->participants) {
        if (entry->barrier) {
            entry->document.finishCollaborationCommitNotificationBarrier(committed);
            entry->barrier = false;
        }
    }
}
}

// A group is admitted in full before the first history entry moves. Native
// replay runs under the same locks/barriers as reference rewriting; observers
// see the complete group only after every revision has been published.
bool App::Internal::PreparedLabelReferenceUpdates::replay(
    Document& source, bool undo, int transactionId, bool grouped)
{
    // Even an empty stack must reject history control inside a prepared
    // mutation or read-only postcondition before inspecting group membership.
    source.ensureCollaborationTransactionControlAllowed();
    enforceAtomicPresentationMutationTarget(source);
    const bool wasReplaying = std::exchange(historyReplayActive, true);
    const auto replayGuard = Base::ScopeGuard([&] { historyReplayActive = wasReplaying; });
    const auto replayOne = [undo](Document& document, int id) {
        return undo ? document.undoCompatibilityTransactionImpl(id)
                    : document.redoCompatibilityTransactionImpl(id);
    };
    const int id = transactionId ? transactionId : source.getTransactionID(undo);
    if (!id) { return false; }
    const auto membership = source.d->historyGroups.find(id);
    const auto group = membership == source.d->historyGroups.end()
        ? nullptr : membership->second;
    if (!group && transactionId) {
        // An explicit range ending at an ordinary entry can still cross a
        // recorded group. The native single-document loop must never replay
        // that intermediate group without its members.
        int remaining = undo ? source.getAvailableUndos(id) : source.getAvailableRedos(id);
        if (undo && source.d->activeUndoTransaction) { --remaining; }
        const auto& history = undo ? source.mUndoTransactions : source.mRedoTransactions;
        for (auto it = history.rbegin(); remaining > 0 && it != history.rend(); ++it, --remaining) {
            if (source.d->historyGroups.contains((*it)->getID())) {
                throw Base::RuntimeError("grouped history range requires coordinated replay");
            }
        }
    }
    if (!group && (!grouped || !groupedReplayEnabled)) {
        return replayOne(source, transactionId);
    }
    struct Participant
    {
        Document* document;
        std::unique_ptr<DocumentCollaborationService::LifecyclePin> pin;
        std::unique_lock<std::recursive_mutex> lock;
        bool barrier {false};
        bool suppressed {false};
        int steps {0};
        int completed {0};
        std::optional<DocumentRevisionPublicationReservation> reservation;
        std::vector<DocumentRevisionObservation> published;
    };
    // Snapshot the live lifetime gates and admit each document before reading
    // its state. A closing document refuses the pin; a busy one refuses the
    // try-lock. Neither path dereferences an unadmitted pointer.
    std::vector<Participant> participants;
    for (const auto& gate : GetApplication().activeCollaborationServiceLifetimeGates()) {
        auto pin = std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
        auto* document = pin->document();
        if (!document) {
            throw Base::RuntimeError("grouped history participant is closing");
        }
        std::unique_lock lock(document->collaborationCommitMutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            throw Base::RuntimeError("grouped history admission is busy; retry");
        }
        const int steps = undo ? document->getAvailableUndos(id) : document->getAvailableRedos(id);
        if (steps) {
            participants.push_back({document, std::move(pin), std::move(lock), false, false, steps, 0, {}, {}});
        }
    }
    // Match the former application map traversal order for observer replay.
    std::ranges::sort(participants, [](const Participant& left, const Participant& right) {
        return std::string_view(left.document->getName())
            < std::string_view(right.document->getName());
    });
    if (group) {
        for (const auto& member : *group) {
            if (const auto hook = historyMemberHook.load()) { hook(member.document, "replay"); }
            const auto found = std::ranges::find_if(participants, [&](const Participant& peer) {
                return peer.document->collaborationRevisions().documentIdentity()
                    == member.identity;
            });
            if (found == participants.end()) {
                throw Base::RuntimeError("incomplete grouped history; replay refused");
            }
        }
    }
    if (participants.size() <= 1) {
        participants.clear();
        return replayOne(source, transactionId);
    }
    for (auto& entry : participants) {
        auto& document = *entry.document;
        if (document.collaborationIdentity().state != DocumentLifecycleState::Live
            || document.collaborationCommitPoisoned()
            || document.collaborationNestedRecomputeCaptureBlocked()
            || document.hasPendingTransaction()
            || document.getBookedTransactionID() != 0
            || document.testStatus(Document::Recomputing)
            || document.collaborationLifecycleMutationBlocked()
            || document.recomputeCoordinator().hasPendingWork()
            || document.testStatus(Document::Restoring)) {
            throw Base::RuntimeError("grouped history participant has active work; retry after it ends");
        }
    }
    for (const auto& entry : participants) {
        const auto& history = undo ? entry.document->mUndoTransactions : entry.document->mRedoTransactions;
        int remaining = entry.steps;
        for (auto it = history.rbegin(); remaining > 0 && it != history.rend(); ++it, --remaining) {
            const auto found = entry.document->d->historyGroups.find((*it)->getID());
            if (found == entry.document->d->historyGroups.end()) { continue; }
            for (const auto& member : *found->second) {
                if (!std::ranges::any_of(participants, [&](const auto& peer) {
                    return peer.document->collaborationRevisions().documentIdentity() == member.identity
                        && (undo ? peer.document->getAvailableUndos((*it)->getID())
                                 : peer.document->getAvailableRedos((*it)->getID())) <= peer.steps
                        && (undo ? peer.document->getAvailableUndos((*it)->getID())
                                 : peer.document->getAvailableRedos((*it)->getID())) > 0;
                })) {
                    throw Base::RuntimeError("incomplete grouped history range; replay refused");
                }
            }
        }
    }
    std::vector<Document*> admitted;
    admitted.reserve(participants.size());
    for (const auto& entry : participants) {
        admitted.push_back(entry.document);
    }
    const auto finish = [&](bool committed) noexcept {
        replayParticipants.clear();
        for (auto& entry : participants) {
            entry.reservation.reset();
            if (entry.barrier) {
                entry.document->setCollaborationRevisionPublicationSuppressed(entry.suppressed);
            }
            if (entry.lock.owns_lock()) {
                entry.lock.unlock();
            }
        }
        for (auto& entry : participants) {
            if (entry.barrier) {
                entry.document->finishCollaborationCommitNotificationBarrier(committed);
                entry.barrier = false;
            }
        }
    };
    const auto rebuildDependencies = [&] {
        // Paste may run before the referenced document's Label is restored.
        // Rebuild runtime graphs once all values in the group are in place.
        for (auto& entry : participants) {
            for (auto* object : entry.document->getObjects()) {
                std::vector<Property*> properties;
                object->getPropertyList(properties);
                for (auto* property : properties) {
                    if (auto* expressions = dynamic_cast<PropertyExpressionContainer*>(property)) {
                        expressions->onContainerRestored();
                        object->clearOutListCache();
                    }
                }
            }
        }
    };
    try {
        for (auto& entry : participants) {
            auto& document = *entry.document;
            document.beginCollaborationCommitNotificationBarrier();
            entry.barrier = true;
            entry.suppressed = document.collaborationRevisionPublicationSuppressed();
            document.setCollaborationRevisionPublicationSuppressed(true);
            entry.reservation.emplace(document.collaborationRevisions().reservePublication(
                {}, {{DocumentRevisionKey::unknownModelMutation(), std::nullopt}}));
            if (!entry.reservation->ready()) {
                throw Base::RuntimeError("grouped history publication refused");
            }
        }
        replayParticipants.swap(admitted);
        for (auto& entry : participants) {
            Base::FlagToggler<bool> grant(entry.document->d->collaborationTransactionControlGranted, false);
            for (int i = 0; i < entry.steps; ++i) {
                if (!replayOne(*entry.document, 0)) {
                    throw Base::RuntimeError("grouped history replay refused");
                }
                ++entry.completed;
            }
        }
        rebuildDependencies();
    }
    catch (...) {
        // Keep barriers and admission until inverse replay has compensated every
        // completed participant. An unprovable restore quarantines the group.
        bool restored = true;
        for (auto it = participants.rbegin(); it != participants.rend(); ++it) {
            try {
                Base::FlagToggler<bool> grant(it->document->d->collaborationTransactionControlGranted, false);
                while (it->completed > 0) {
                    const bool ok = undo ? it->document->redoCompatibilityTransactionImpl(0)
                                         : it->document->undoCompatibilityTransactionImpl(0);
                    if (!ok) { restored = false; break; }
                    --it->completed;
                }
            }
            catch (...) { restored = false; }
        }
        if (restored) {
            try { rebuildDependencies(); }
            catch (...) { restored = false; }
        }
        if (!restored) {
            for (auto& entry : participants) {
                entry.document->poisonCollaborationCommit("grouped history compensation failed");
            }
        }
        finish(false);
        throw;
    }
    for (auto& entry : participants) {
        if (!entry.reservation->commitPrepared(entry.published)) {
            entry.document->poisonCollaborationCommit("grouped history publication failed");
        }
    }
    finish(true);
    return true;
}

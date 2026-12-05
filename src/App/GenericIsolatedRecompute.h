// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "CollaborativeOperationRegistry.h"
#include "DocumentRecomputeCoordinator.h"

#include <FCGlobal.h>

#include <atomic>
#include <functional>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace App
{

class Document;
class DocumentObject;

inline constexpr std::string_view GenericIsolatedRecomputeOperationType =
    "App.GenericIsolatedRecompute";

namespace Internal
{

using RecomputeLiveMembers = std::unordered_set<const DocumentObject*>;

[[nodiscard]] AppExport RecomputeLiveMembers recomputeLiveMembers(const Document& document);
struct RecomputeOutgoingEdge;
using AdmitRecomputeDependency = std::function<bool(const RecomputeOutgoingEdge&)>;

[[nodiscard]] std::vector<DocumentObject*> planDependencies(
    DocumentObject& object,
    const RecomputeLiveMembers& liveMembers,
    bool fineGrained,
    const AdmitRecomputeDependency& admitForeign = {}
);

/** Register both trusted sides of the generic isolated-feature protocol. */
AppExport void ensureGenericIsolatedRecomputeRegistered();

/** Fires after getInListRecursive() and before those pointers are dereferenced. */
AppExport std::atomic<void (*)()>& recursiveInListPlanTestHook() noexcept;

/** Build the immutable one-feature or downstream-recursive recompute plan. */
[[nodiscard]] AppExport DocumentRecomputeRequest makeGenericIsolatedRecomputeRequest(
    Document& document,
    DocumentObject& feature,
    bool recursive,
    bool preserveLegacyRevisionSemantics = true,
    bool ownerThreadExecution = false);

/** Build an immutable plan for an already dependency-filtered feature set. */
[[nodiscard]] AppExport DocumentRecomputeRequest makeGenericIsolatedRecomputeRequest(
    Document& document,
    const std::vector<DocumentObject*>& features,
    std::string_view provenance,
    std::string_view coalescingPrefix,
    bool preserveLegacyRevisionSemantics = false,
    bool forceExecution = false,
    bool ownerThreadExecution = false);

/** Reduce a Persistence archive to entry names plus uncompressed contents.
 *  Exposed so the timestamp-independence of property equality is directly
 *  testable; returns the input unchanged when the archive cannot be walked. */
[[nodiscard]] AppExport std::string canonicalRecomputeArchiveContents(
    const std::string& archiveBytes);

/** Narrow friend used only by the isolated worker implementation. */
class GenericIsolatedRecomputeAccess;

}  // namespace Internal
}  // namespace App

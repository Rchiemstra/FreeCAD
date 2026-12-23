// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "../DocumentCommandHandle.h"
#include "../DocumentRecomputeCoordinator.h"

#include <utility>

namespace App::Internal
{

// Match the lane's legacy recompute view without requiring a live lane.
static DocumentRecomputeSnapshot recomputeSnapshotFromObservation(
    const DocumentCommandRecomputeObservation& observation)
{
    DocumentRecomputeSnapshot snapshot;
    snapshot.id = observation.id;
    snapshot.state = static_cast<DocumentRecomputeState>(static_cast<int>(observation.state));
    snapshot.completedFeatures = observation.completedFeatures;
    snapshot.failedFeatures = observation.failedFeatures;
    snapshot.totalFeatures = observation.totalFeatures;
    snapshot.ownerThreadFeatures = observation.ownerThreadFeatures;
    snapshot.progress = observation.progress;
    snapshot.diagnostic = observation.diagnostic;
    snapshot.conflicts = observation.conflicts;
    snapshot.features.reserve(observation.features.size());
    for (const auto& feature : observation.features) {
        DocumentRecomputeFeatureSnapshot copied;
        copied.featureId = feature.featureId;
        copied.state =
            static_cast<DocumentRecomputeFeatureState>(static_cast<int>(feature.state));
        copied.diagnostic = feature.diagnostic;
        copied.executed = feature.executed;
        copied.ownerThreadExecution = feature.ownerThreadExecution;
        copied.conflicts = feature.conflicts;
        snapshot.features.push_back(std::move(copied));
    }
    return snapshot;
}

} // namespace App::Internal

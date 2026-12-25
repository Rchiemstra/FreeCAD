// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <FCGlobal.h>

#include "GeometryJobManager.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>

namespace App::Internal
{

struct GeometryProcessBackendOptions
{
    std::filesystem::path executable;
    std::filesystem::path workspaceRoot;
    std::chrono::milliseconds pollInterval {10};
    std::chrono::milliseconds startupHeartbeatTimeout {30'000};
    std::chrono::milliseconds heartbeatTimeout {2'000};
    std::chrono::milliseconds terminationGrace {500};
    std::chrono::hours completedArtifactRetention {24};
    /** Test seam: called when a job is prepared, right before its worker would start. */
    std::function<void(GeometryJobId)> workerPrepared;
    /** Test seam: called on the job thread after progress is published. */
    std::function<void(GeometryJobId, const GeometryJobProgress&)> progressPublished;
};

/** FREECAD_GEOMETRY_WORKER_TIME_SCALE, from 1 (also when it is not set) to 100. Set it where the
 *  worker runs many times slower than normal, such as under Valgrind; a worker that stops is still
 *  noticed, only later. */
AppExport int geometryWorkerTimeScale();

/** Options of the application's own backend: the defaults, with the two heartbeat limits stretched by
 *  geometryWorkerTimeScale(). */
AppExport GeometryProcessBackendOptions applicationGeometryProcessBackendOptions();

/** Private process owner used only by the App-owned GeometryJobManager. */
class GeometryJobProcessBackend
{
public:
    GeometryJobProcessBackend(GeometryJobManager& manager,
                              GeometryProcessBackendOptions options);
    ~GeometryJobProcessBackend();

    GeometryJobProcessBackend(const GeometryJobProcessBackend&) = delete;
    GeometryJobProcessBackend& operator=(const GeometryJobProcessBackend&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace App::Internal

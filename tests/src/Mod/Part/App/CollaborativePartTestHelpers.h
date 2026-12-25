// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <App/Application.h>
#include <App/DocumentCollaborationService.h>
#include <App/GeometryJobManager.h>
#include <src/TimeScale.h>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace App::Internal
{

class GeometryJobManagerTestAccess
{
public:
    static std::optional<App::GeometryJobStatus> waitForTerminal(
        App::GeometryJobManager& manager,
        App::GeometryJobId id,
        std::chrono::steady_clock::time_point deadline)
    {
        return manager.waitForTerminal(id, deadline);
    }
};

}  // namespace App::Internal

namespace CollaborativePartTestSupport
{

/// Block on the geometry job's terminal event instead of polling.  The deadline
/// is only a hang guard: production already terminates a job after its own
/// five-minute worker deadline, which is shorter than this at every time scale.
inline App::PreparedEditExecutionSnapshot waitForPreparedEditTerminal(
    App::DocumentCollaborationService& service,
    App::PreparedEditExecutionId executionId,
    std::string_view timeoutMessage)
{
    constexpr auto isolatedExecutionBit = App::PreparedEditExecutionId {1} << 63;
    if ((executionId & isolatedExecutionBit) == 0) {
        throw std::runtime_error("Part preparation did not use an isolated geometry worker");
    }
    const auto jobId = static_cast<App::GeometryJobId>(executionId & ~isolatedExecutionBit);
    const auto deadline =
        std::chrono::steady_clock::now() + tests::scaledTimeout(std::chrono::minutes(10));
    static_cast<void>(App::Internal::GeometryJobManagerTestAccess::waitForTerminal(
        App::GetApplication().geometryJobManager(), jobId, deadline));
    const auto status = service.preparedEditStatus(executionId);
    if (!status) {
        throw std::runtime_error("isolated Part preparation is no longer available");
    }
    if (status->status == App::PreparedEditExecutionStatus::Queued
        || status->status == App::PreparedEditExecutionStatus::Running) {
        static_cast<void>(service.cancelPreparedEdit(executionId));
        throw std::runtime_error(std::string(timeoutMessage));
    }
    return *status;
}

}  // namespace CollaborativePartTestSupport

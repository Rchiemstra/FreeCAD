// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <atomic>
#include <string>
#include <utility>

namespace AssemblyGui
{
// One outstanding refresh per edit session. The token can outlive the view.
class SolverRefreshSession
{
public:
    SolverRefreshSession(std::string document, std::string object)
        : documentName(std::move(document))
        , objectName(std::move(object))
        , state(State::Idle)
    {}

    const std::string documentName;
    const std::string objectName;

    bool request()
    {
        State idle = State::Idle;
        return state.compare_exchange_strong(idle, State::Queued);
    }
    bool pending() const { return state.load() == State::Queued; }
    bool consume()
    {
        State queued = State::Queued;
        return state.compare_exchange_strong(queued, State::Idle);
    }
    void cancel() { state.store(State::Ended); }

private:
    enum class State { Ended, Idle, Queued };
    std::atomic<State> state;
};
}  // namespace AssemblyGui

// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <FCGlobal.h>

#include <App/private/MainThreadSignalTestHooks.h>

namespace Gui::Test
{
/// Identity of the hooks installed by Gui::Application. Test-only evidence of
/// the genuine GUI owner, independent of the hooks currently installed.
[[nodiscard]] GuiExport App::Test::MainThreadSignalHooks mainThreadSignalHooks() noexcept;
}  // namespace Gui::Test

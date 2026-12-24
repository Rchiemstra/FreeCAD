// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <QString>
#include <FCGlobal.h>
#include <atomic>

namespace Gui::Internal
{
GuiExport bool isSoftwareRenderer(const QString& renderer);

class GuiExport SoftwareRendererWarning
{
public:
    bool warnCurrentContext();
    bool warnIfNeeded(const QString& renderer, const QString& platform, bool interactive);

private:
    std::atomic_bool warned {false};
};
}  // namespace Gui::Internal

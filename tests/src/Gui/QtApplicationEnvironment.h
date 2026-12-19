// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

class QString;

namespace Gui::Test
{
/// Initialize the shared GUI fixture. Isolated headless tests may omit the window.
void ensureGuiApplication(bool createMainWindow = true);

/// Run exactly one test in a fresh process with a private FreeCAD home.
void expectIsolatedGuiTest(const QString& testName, const QString& childMarker);
}

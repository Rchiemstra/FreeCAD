// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <functional>
#include <utility>

#include <QObject>
#include <QPointer>

class QApplication;
class QWidget;
class QWindow;

namespace Gui
{

// WSLg can display the last frame of an unmapped X11 popup for another
// second (microsoft/wslg#1495). Keep menu-bar dropdowns in the main window's
// X11 surface when they fit. Qt still owns the popup, input grabs and layout.
class WslgMenuEventFilter: public QObject
{
public:
    using Reparent = std::function<bool(QWindow*, QWindow*)>;

    WslgMenuEventFilter(QObject* parent, Reparent reparent, std::function<void()> syncDisplay)
        : QObject(parent)
        , reparent(std::move(reparent))
        , syncDisplay(std::move(syncDisplay))
    {}

    static void install(QApplication* app);

protected:
    bool eventFilter(QObject* object, QEvent* event) override;

private:
    void embedDropdown(QWidget* owner, QWindow* window);

    Reparent reparent;
    std::function<void()> syncDisplay;
    QPointer<QWindow> embedded;
};

}  // namespace Gui

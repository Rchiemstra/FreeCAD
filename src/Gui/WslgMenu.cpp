// SPDX-License-Identifier: LGPL-2.1-or-later

#include "WslgMenu.h"

#include <QApplication>
#include <QEvent>
#include <QLibrary>
#include <QMenu>
#include <QMenuBar>
#include <QWindow>

namespace Gui
{

#if defined(Q_OS_LINUX) && QT_CONFIG(xcb)
QFunctionPointer WslgMenuEventFilter::resolveX11(const char* name)
{
    return QLibrary::resolve(QStringLiteral("X11"), 6, name);
}

bool WslgMenuEventFilter::install(QApplication* app, bool wslg, Resolver resolve)
{
    if (!wslg) {
        return false;
    }
    auto* native = app->nativeInterface<QNativeInterface::QX11Application>();
    if (!native || !native->display()) {
        return false;
    }
    auto* display = native->display();

    // As in ViewDropDocking, use Qt's own connection without requiring Xlib
    // headers or a link-time dependency on X11 for other platforms.
    using Window = unsigned long;
    using Root = Window (*)(Display*);
    using Translate = int (*)(Display*, Window, Window, int, int, int*, int*, Window*);
    using Reparent = int (*)(Display*, Window, Window, int, int);
    using Sync = int (*)(Display*, int);
    auto root = reinterpret_cast<Root>(resolve("XDefaultRootWindow"));
    auto translate = reinterpret_cast<Translate>(resolve("XTranslateCoordinates"));
    auto reparent = reinterpret_cast<Reparent>(resolve("XReparentWindow"));
    auto sync = reinterpret_cast<Sync>(resolve("XSync"));
    if (!root || !translate || !reparent || !sync) {
        return false;
    }

    auto setParent = [=](QWindow* popup, QWindow* parent) {
        const Window target = parent ? parent->winId() : root(display);
        const Window child = popup->winId();
        // X11 coordinates are in native pixels, including on scaled displays.
        int x = 0, y = 0;
        Window ignored = 0;
        if (!translate(display, child, target, 0, 0, &x, &y, &ignored)) {
            return false;
        }
        reparent(display, child, target, x, y);
        sync(display, false);
        return true;
    };
    // QGuiApplication::sync() would dispatch unrelated events during hide.
    app->installEventFilter(new WslgMenuEventFilter(app, setParent, [=] { sync(display, false); }));
    return true;
}
#endif

bool WslgMenuEventFilter::eventFilter(QObject* object, QEvent* event)
{
    if (event->type() != QEvent::Show && event->type() != QEvent::Hide) {
        return false;
    }
    auto* menu = qobject_cast<QMenu*>(object);
    if (!menu || menu->windowType() != Qt::Popup || !menu->windowHandle()) {
        return false;
    }
    QWindow* window = menu->windowHandle();
    if (event->type() == QEvent::Show) {
        QPointer<QWidget> owner;
        if (auto* bar = qobject_cast<QMenuBar*>(menu->parentWidget())) {
            if (embedded.isEmpty()) {
                owner = bar->window();
            }
        }
        else {
            // Toolbars, Panels and submenus are attached to a QAction of the
            // active popup menu. During Show the active popup is still the
            // menu opening this one.
            auto* popup = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            auto* action = popup ? popup->activeAction() : nullptr;
            if (action && action->menu() == menu) {
                owner = embedded.value(popup->windowHandle());
            }
            else {
                // Context menus and button menus are top-level popups without
                // a menu bar or popup parent. Keep them on the active window;
                // an inactive parent (e.g. the main window's NaviCube menu over
                // a floating view) would put the menu behind the clicked view.
                auto* parent = menu->parentWidget();
                auto* parentWindow = parent && !qobject_cast<QMenu*>(parent)
                    ? parent->window()
                    : nullptr;
                owner = parentWindow && parentWindow->isActiveWindow()
                    ? parentWindow
                    : QApplication::activeWindow();
            }
        }

        // Qt sets the final geometry after the widget Show event.
        // visibleChanged runs just before the native map or unmap.
        connect(window, &QWindow::visibleChanged, this, [this, window, owner](bool visible) {
            if (!window->handle()) {
                return;
            }
            if (visible) {
                embedDropdown(owner, window);
            }
            else if (!embedded.contains(window)) {
                // A popup extending beyond its owner must remain top-level.
                // Minimize the stale frame before XWayland drops the surface.
                window->resize(1, 1);
                syncDisplay();
            }
        });
    }
    else if (window->disconnect(this)) {
        // Reparent only after unmapping. X11 remaps a visible window
        // automatically when its parent changes.
        if (embedded.remove(window)) {
            if (window->handle()) {
                reparent(window, nullptr);
            }
        }
        else if (!window->isVisible() && window->size() == QSize(1, 1)) {
            window->resize(menu->size());
        }
    }
    return false;
}

void WslgMenuEventFilter::embedDropdown(QWidget* owner, QWindow* window)
{
    if (!owner || !owner->isVisible() || !owner->windowHandle()) {
        return;
    }
    const QRect bounds(owner->mapFromGlobal(window->position()), window->size());
    if (owner->rect().contains(bounds) && reparent(window, owner->windowHandle())) {
        embedded.insert(window, owner);
        connect(window, &QObject::destroyed, this, [this, window] { embedded.remove(window); });
    }
}

}  // namespace Gui

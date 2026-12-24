// SPDX-License-Identifier: LGPL-2.1-or-later

#include "PreCompiled.h"
#include "SoftwareRendererWarning.h"

#include <App/Application.h>
#include <Base/Console.h>

#include <QGuiApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>

namespace Gui::Internal
{
bool isSoftwareRenderer(const QString& renderer)
{
    return renderer.contains(QLatin1String("llvmpipe"), Qt::CaseInsensitive)
        || renderer.contains(QLatin1String("softpipe"), Qt::CaseInsensitive)
        || renderer.contains(QLatin1String("GDI Generic"), Qt::CaseInsensitive);
}

namespace
{
bool isHeadlessTestPlatform(const QString& platform)
{
    return platform.compare(QLatin1String("offscreen"), Qt::CaseInsensitive) == 0
        || platform.compare(QLatin1String("minimal"), Qt::CaseInsensitive) == 0
        || platform.compare(QLatin1String("minimalegl"), Qt::CaseInsensitive) == 0;
}
}  // namespace

bool SoftwareRendererWarning::warnCurrentContext()
{
    auto* context = QOpenGLContext::currentContext();
    if (!context) {
        return false;
    }
    const auto* renderer = reinterpret_cast<const char*>(
        context->functions()->glGetString(GL_RENDERER));
    return warnIfNeeded(QString::fromUtf8(renderer), QGuiApplication::platformName(),
                        App::Application::Config()["RunMode"] == "Gui");
}

bool SoftwareRendererWarning::warnIfNeeded(const QString& renderer, const QString& platform,
                                           bool interactive)
{
    const auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/View");
    if (!preferences->GetBool("WarnOnSoftwareRenderer", true) || !interactive
        || isHeadlessTestPlatform(platform) || !isSoftwareRenderer(renderer)
        || warned.exchange(true, std::memory_order_relaxed)) {
        return false;
    }
    Base::Console().warning(
        "The 3D view is using the software OpenGL renderer '{}'. "
        "Check that the graphics driver is installed and working.\n",
        renderer.toStdString()
    );
    return true;
}
}  // namespace Gui::Internal

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <App/Application.h>
#include <App/Document.h>
#include <Base/Console.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/SoftwareRendererWarning.h>
#include <Gui/PreferencePages/DlgSettings3DViewImp.h>
#include <Gui/View3DInventor.h>
#include <Gui/View3DInventorViewer.h>
#include <src/App/InitApplication.h>
#include "QtApplicationEnvironment.h"
#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QEvent>
#include <QGuiApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <algorithm>
#include <string>
#include <vector>

TEST(SoftwareRendererWarning, recognizesSoftwareNamesCaseInsensitively)
{
    using Gui::Internal::isSoftwareRenderer;
    EXPECT_TRUE(isSoftwareRenderer(QStringLiteral("llvmpipe (LLVM 20.1.2, 256 bits)")));
    EXPECT_TRUE(isSoftwareRenderer(QStringLiteral("Mesa SOFTPIPE")));
    EXPECT_TRUE(isSoftwareRenderer(QStringLiteral("gDi GeNeRiC")));
    EXPECT_FALSE(isSoftwareRenderer(QStringLiteral("NVIDIA GeForce RTX")));
    EXPECT_FALSE(isSoftwareRenderer(QString {}));
}

TEST(SoftwareRendererWarning, warnsOnlyOnceAndIgnoresHeadlessPlatforms)
{
    tests::initApplication();
    class RendererWarnings: public Base::ILogger
    {
    public:
        void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (level == Base::LogStyle::Warning
                && message.find("software OpenGL renderer") != std::string::npos) {
                messages.push_back(message);
            }
        }
        std::vector<std::string> messages;
    } observer;
    Base::Console().attachObserver(&observer);
    const auto detach = qScopeGuard([&] { Base::Console().detachObserver(&observer); });
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/View");
    const auto values = preferences->GetBoolMap();
    const bool hadPreference = std::any_of(values.begin(), values.end(), [](const auto& entry) {
        return entry.first == "WarnOnSoftwareRenderer";
    });
    const bool oldValue = preferences->GetBool("WarnOnSoftwareRenderer", true);
    const auto restore = qScopeGuard([&] {
        if (hadPreference) {
            preferences->SetBool("WarnOnSoftwareRenderer", oldValue);
        }
        else {
            preferences->RemoveBool("WarnOnSoftwareRenderer");
        }
    });
    preferences->RemoveBool("WarnOnSoftwareRenderer");
    Gui::Internal::SoftwareRendererWarning warning;
    const auto software = QStringLiteral("llvmpipe (LLVM 20.1.2, 256 bits)");
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("offscreen"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("minimal"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("MinimalEGL"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QStringLiteral("hardware"), QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QString {}, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("xcb"), false));
    preferences->SetBool("WarnOnSoftwareRenderer", false);
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_TRUE(observer.messages.empty());
    preferences->RemoveBool("WarnOnSoftwareRenderer");
    EXPECT_TRUE(warning.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QStringLiteral("softpipe"), QStringLiteral("wayland"), true));
    ASSERT_EQ(observer.messages.size(), 1U);
    EXPECT_NE(observer.messages.front().find(software.toStdString()), std::string::npos);
    EXPECT_NE(observer.messages.front().find("graphics driver"), std::string::npos);

    preferences->SetBool("WarnOnSoftwareRenderer", true);
    Gui::Internal::SoftwareRendererWarning explicitlyEnabled;
    EXPECT_TRUE(explicitlyEnabled.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_EQ(observer.messages.size(), 2U);
}

TEST(SoftwareRendererWarning, safelyHandlesNoCurrentContext)
{
    ASSERT_EQ(QOpenGLContext::currentContext(), nullptr);
    Gui::Internal::SoftwareRendererWarning warning;
    EXPECT_FALSE(warning.warnCurrentContext());
}

TEST(SoftwareRendererWarning, safelyHandlesCurrentContext)
{
    Gui::Test::ensureGuiApplication(false);
    QOpenGLContext context;
    if (!context.create()) {
        GTEST_SKIP() << "OpenGL context unavailable on this platform";
    }
    QOffscreenSurface surface;
    surface.setFormat(context.format());
    surface.create();
    if (!surface.isValid() || !context.makeCurrent(&surface)) {
        GTEST_SKIP() << "OpenGL offscreen surface unavailable on this platform";
    }
    const auto release = qScopeGuard([&] { context.doneCurrent(); });
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/View");
    const auto values = preferences->GetBoolMap();
    const bool hadPreference = std::any_of(values.begin(), values.end(), [](const auto& entry) {
        return entry.first == "WarnOnSoftwareRenderer";
    });
    const bool oldValue = preferences->GetBool("WarnOnSoftwareRenderer", true);
    const auto restore = qScopeGuard([&] {
        if (hadPreference) {
            preferences->SetBool("WarnOnSoftwareRenderer", oldValue);
        }
        else {
            preferences->RemoveBool("WarnOnSoftwareRenderer");
        }
    });
    preferences->SetBool("WarnOnSoftwareRenderer", false);
    Gui::Internal::SoftwareRendererWarning warning;
    EXPECT_FALSE(warning.warnCurrentContext());

}

TEST(SoftwareRendererWarning, preferencePageRoundTrip)
{
    constexpr auto marker = "FREECAD_TEST_RENDERER_PREFERENCE_PAGE";
    Gui::Test::ensureGuiApplication(false);
    QOpenGLContext context;
    if (!context.create()) {
        GTEST_SKIP() << "OpenGL context unavailable for 3D View preferences";
    }
    QOffscreenSurface surface;
    surface.setFormat(context.format());
    surface.create();
    if (!surface.isValid() || !context.makeCurrent(&surface)) {
        GTEST_SKIP() << "OpenGL offscreen surface unavailable for 3D View preferences";
    }
    context.doneCurrent();
    if (!qEnvironmentVariableIsSet(marker)) {
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("SoftwareRendererWarning.preferencePageRoundTrip"),
            QString::fromLatin1(marker));
        return;
    }
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/View");
    preferences->RemoveBool("WarnOnSoftwareRenderer");
    Gui::Dialog::DlgSettings3DViewImp page;
    auto* checkbox = page.findChild<QCheckBox*>(QStringLiteral("CheckBox_warnOnSoftwareRenderer"));
    ASSERT_NE(checkbox, nullptr);
    page.loadSettings();
    EXPECT_TRUE(checkbox->isChecked());
    checkbox->setChecked(false);
    page.saveSettings();
    EXPECT_FALSE(preferences->GetBool("WarnOnSoftwareRenderer", true));
    checkbox->setChecked(true);
    page.loadSettings();
    EXPECT_FALSE(checkbox->isChecked());
    checkbox->setChecked(true);
    page.saveSettings();
    EXPECT_TRUE(preferences->GetBool("WarnOnSoftwareRenderer", false));
}

TEST(SoftwareRendererWarning, realViewWarnsOnSoftwareRenderer)
{
#ifdef Q_OS_LINUX
    constexpr auto marker = "FREECAD_TEST_SOFTWARE_RENDERER_VIEW";
    if (!qEnvironmentVariableIsSet(marker)) {
        GTEST_SKIP() << "Runs in the Xvfb child of graphicalPathsWhenOffscreen";
    }
    class RendererWarnings: public Base::ILogger
    {
    public:
        void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (level == Base::LogStyle::Warning
                && message.find("software OpenGL renderer") != std::string::npos) {
                messages.push_back(message);
            }
        }
        std::vector<std::string> messages;
    } observer;
    Gui::Test::ensureGuiApplication(true);
    auto* window = Gui::MainWindow::getInstance();
    ASSERT_NE(window, nullptr);
    Base::Console().attachObserver(&observer);
    const auto detach = qScopeGuard([&] { Base::Console().detachObserver(&observer); });
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/View");
    preferences->SetBool("WarnOnSoftwareRenderer", true);
    auto& config = App::Application::Config();
    const auto previousRunMode = config.find("RunMode");
    const bool hadRunMode = previousRunMode != config.end();
    const std::string oldRunMode = hadRunMode ? previousRunMode->second : std::string {};
    config["RunMode"] = "Gui";
    const auto restoreRunMode = qScopeGuard([&] {
        if (hadRunMode) {
            config["RunMode"] = oldRunMode;
        }
        else {
            config.erase("RunMode");
        }
    });
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name = App::GetApplication().getUniqueDocumentName(
        "SoftwareRendererWarning");
    auto* document = App::GetApplication().newDocument(
        name.c_str(), "renderer warning", flags);
    ASSERT_NE(document, nullptr);
    const auto closeDocument = qScopeGuard([&] {
        if (App::GetApplication().getDocument(name.c_str())) {
            App::GetApplication().closeDocument(name.c_str());
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    });
    auto* guiDocument = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(guiDocument, nullptr);
    auto* view = dynamic_cast<Gui::View3DInventor*>(
        guiDocument->createView(Gui::View3DInventor::getClassTypeId()));
    ASSERT_NE(view, nullptr);
    window->resize(640, 480);
    window->show();
    view->resize(320, 240);
    view->show();
    guiDocument->setActiveWindow(view);
    QApplication::processEvents();
    auto* glWidget = qobject_cast<QOpenGLWidget*>(view->getViewer()->getGLWidget());
    ASSERT_NE(glWidget, nullptr);
    glWidget->grabFramebuffer();
    ASSERT_EQ(observer.messages.size(), 1U);
    EXPECT_NE(observer.messages.front().find("llvmpipe"), std::string::npos)
        << observer.messages.front();
    EXPECT_NE(observer.messages.front().find("graphics driver"), std::string::npos);
#else
    GTEST_SKIP() << "Xvfb is only used on Linux";
#endif
}

// Exercise the real context and preference page when the offscreen Qt plugin
// cannot create OpenGL contexts. The subprocess keeps its display and settings
// isolated, and uses the same instrumented executable as the parent.
TEST(SoftwareRendererWarning, graphicalPathsWhenOffscreen)
{
#ifdef Q_OS_LINUX
    Gui::Test::ensureGuiApplication(false);
    if (QGuiApplication::platformName() != QLatin1String("offscreen")) {
        GTEST_SKIP() << "Only needed for the offscreen platform";
    }
    const auto xvfb = QStandardPaths::findExecutable(QStringLiteral("Xvfb"));
    if (xvfb.isEmpty()) {
        GTEST_SKIP() << "Xvfb is unavailable";
    }
    QTemporaryDir home;
    ASSERT_TRUE(home.isValid());
    QProcess server;
    server.start(xvfb, {QStringLiteral("-displayfd"), QStringLiteral("1"),
                        QStringLiteral("-screen"), QStringLiteral("0"),
                        QStringLiteral("1024x768x24"), QStringLiteral("-nolisten"),
                        QStringLiteral("tcp")});
    const auto stop = qScopeGuard([&] {
        if (server.state() != QProcess::NotRunning) {
            server.terminate();
            if (!server.waitForFinished(5000)) {
                server.kill();
                server.waitForFinished(5000);
            }
        }
    });
    ASSERT_TRUE(server.waitForStarted(10000));
    ASSERT_TRUE(server.waitForReadyRead(10000)) << server.readAllStandardError().toStdString();
    const auto display = QString::fromLatin1(server.readLine()).trimmed();
    ASSERT_FALSE(display.isEmpty());
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("DISPLAY"), QStringLiteral(":") + display);
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("xcb"));
    const auto data = home.filePath(QStringLiteral("data"));
    const auto config = home.filePath(QStringLiteral("config"));
    const auto temp = home.filePath(QStringLiteral("tmp"));
    ASSERT_TRUE(QDir().mkpath(data));
    ASSERT_TRUE(QDir().mkpath(config));
    ASSERT_TRUE(QDir().mkpath(temp));
    env.insert(QStringLiteral("HOME"), home.path());
    env.insert(QStringLiteral("FREECAD_USER_HOME"), home.path());
    env.insert(QStringLiteral("FREECAD_USER_DATA"), data);
    env.insert(QStringLiteral("FREECAD_USER_TEMP"), temp);
    env.insert(QStringLiteral("TMPDIR"), temp);
    env.insert(QStringLiteral("XDG_DATA_HOME"), data);
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), config);
    env.insert(QStringLiteral("FREECAD_TEST_RENDERER_PREFERENCE_PAGE"), QStringLiteral("1"));
    env.insert(QStringLiteral("FREECAD_TEST_SOFTWARE_RENDERER_VIEW"), QStringLiteral("1"));
    env.insert(QStringLiteral("LIBGL_ALWAYS_SOFTWARE"), QStringLiteral("1"));
    env.insert(QStringLiteral("GALLIUM_DRIVER"), QStringLiteral("llvmpipe"));
    env.remove(QStringLiteral("GTEST_TOTAL_SHARDS"));
    env.remove(QStringLiteral("GTEST_SHARD_INDEX"));
    env.remove(QStringLiteral("GTEST_OUTPUT"));
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("--gtest_filter=SoftwareRendererWarning.safelyHandlesCurrentContext:SoftwareRendererWarning.preferencePageRoundTrip:SoftwareRendererWarning.realViewWarnsOnSoftwareRenderer")});
    ASSERT_TRUE(child.waitForStarted(10000));
    if (!child.waitForFinished(60000)) {
        child.kill();
        child.waitForFinished(5000);
        FAIL() << "Graphical renderer tests timed out";
    }
    const auto output = child.readAllStandardOutput() + child.readAllStandardError();
    EXPECT_EQ(child.exitStatus(), QProcess::NormalExit) << output.toStdString();
    EXPECT_EQ(child.exitCode(), 0) << output.toStdString();
    EXPECT_TRUE(output.contains("[  PASSED  ] 3 tests.")) << output.toStdString();
#else
    GTEST_SKIP() << "Xvfb is only used on Linux";
#endif
}

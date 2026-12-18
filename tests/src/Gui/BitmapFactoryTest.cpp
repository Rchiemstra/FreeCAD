// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QIcon>
#include <QImage>
#include <QPixmap>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QFile>
#include <atomic>
#include <cstdio>

#include <Gui/BitmapFactory.h>
#include <src/App/InitApplication.h>

namespace
{
std::atomic<int> painterWarnings = 0;
std::atomic<QtMessageHandler> previousMessageHandler = nullptr;

void capturePainterWarnings(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (type == QtWarningMsg && message.startsWith(QStringLiteral("QPainter::"))) {
        ++painterWarnings;
    }
    if (auto handler = previousMessageHandler.load()) {
        handler(type, context, message);
    }
    else {
        std::fprintf(stderr, "%s\n", qPrintable(qFormatLogMessage(type, context, message)));
    }
}

class BitmapFactoryTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        static int argc = 1;
        static char executable[] = "Gui_tests_run";
        static char* argv[] = {executable, nullptr};
        if (!QApplication::instance()) {
            new QApplication(argc, argv);
        }
        tests::initApplication();
    }
};
}  // namespace

TEST_F(BitmapFactoryTest, PositionMergeIgnoresMissingPixmaps)
{
    auto& factory = Gui::BitmapFactory();
    QPixmap base(16, 16);
    base.fill(Qt::blue);
    QPixmap overlay(8, 8);
    overlay.fill(Qt::red);
    const QPixmap missing;

    painterWarnings = 0;
    previousMessageHandler = qInstallMessageHandler(capturePainterWarnings);
    const auto restoreHandler = qScopeGuard([] {
        qInstallMessageHandler(previousMessageHandler.load());
        previousMessageHandler = nullptr;
    });

    EXPECT_TRUE(factory.merge(missing, overlay, Gui::BitmapFactoryInst::TopLeft).isNull());
    EXPECT_TRUE(factory.merge(missing, missing, Gui::BitmapFactoryInst::TopLeft).isNull());
    EXPECT_EQ(factory.merge(base, missing, Gui::BitmapFactoryInst::TopLeft).toImage(), base.toImage());
    const QImage merged = factory.merge(base, overlay, Gui::BitmapFactoryInst::TopLeft).toImage();
    ASSERT_FALSE(merged.isNull());
    EXPECT_EQ(merged.pixelColor(0, 0), QColor(Qt::red));
    EXPECT_EQ(merged.pixelColor(15, 15), QColor(Qt::blue));
    EXPECT_EQ(painterWarnings.load(), 0);
}

TEST_F(BitmapFactoryTest, SvgImageAndIconPluginsRenderPixmaps)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("icon.svg"));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    const QByteArray svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
<rect width="16" height="16" fill="#ff0000"/></svg>)";
    ASSERT_EQ(file.write(svg), svg.size());
    file.close();

    EXPECT_FALSE(QPixmap(path).isNull()) << "Qt SVG image plugin is required";
    EXPECT_FALSE(QIcon(path).pixmap(32, 32).isNull()) << "Qt SVG icon plugin is required";
}

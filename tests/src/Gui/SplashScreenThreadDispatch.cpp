// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QPainter>
#include <QPixmap>
#include <QSplashScreen>
#include <QThread>

#include <Base/Console.h>
#include <Gui/SplashScreen.h>

#include "QtApplicationEnvironment.h"

#include <string>
#include <thread>
#include <vector>

namespace
{

class RecordingSplashScreen: public Gui::SplashScreen
{
public:
    RecordingSplashScreen()
        : Gui::SplashScreen(makePixmap())
    {}

    void recordMessage(const std::string& message)
    {
        QObject::connect(
            this,
            &QSplashScreen::messageChanged,
            this,
            [this, expected = QString::fromStdString(message)](const QString& text) {
                if (text == expected) {
                    messageThreads.push_back(QThread::currentThread());
                }
            },
            Qt::DirectConnection
        );
    }

    std::vector<QThread*> messageThreads;

    void drawContents(QPainter* painter) override
    {
        {
            QMutexLocker locker(&mutex);
            paintThreads.push_back(QThread::currentThread());
        }
        Gui::SplashScreen::drawContents(painter);
    }

    void clearPaintThreads()
    {
        QMutexLocker locker(&mutex);
        paintThreads.clear();
    }

    bool paintedOnGuiThreadOnly() const
    {
        QMutexLocker locker(&mutex);
        const QThread* guiThread = QCoreApplication::instance()->thread();
        for (const QThread* thread : paintThreads) {
            if (thread != guiThread) {
                return false;
            }
        }
        return true;
    }

private:
    static QPixmap makePixmap()
    {
        QPixmap pixmap(64, 32);
        pixmap.fill(Qt::white);
        return pixmap;
    }

    mutable QMutex mutex;
    std::vector<QThread*> paintThreads;
};

class SplashScreenThreadDispatchTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication(false);
    }

    void TearDown() override
    {
        QApplication::processEvents();
    }
};

TEST_F(SplashScreenThreadDispatchTest, workerLogIsQueuedToGuiThread)
{
    RecordingSplashScreen splash;
    splash.show();
    splash.showMessage(QStringLiteral("before"), Qt::AlignLeft, Qt::black);
    QApplication::processEvents();
    splash.clearPaintThreads();

    const std::string message = "Splash dispatch worker message";
    splash.recordMessage(message);
    std::thread worker([&] { Base::Console().log("{}", message); });
    worker.join();

    EXPECT_TRUE(splash.messageThreads.empty());
    EXPECT_TRUE(splash.paintedOnGuiThreadOnly());

    QApplication::processEvents();
    EXPECT_EQ(splash.messageThreads, std::vector<QThread*>({QCoreApplication::instance()->thread()}));
    EXPECT_TRUE(splash.paintedOnGuiThreadOnly());
}

TEST_F(SplashScreenThreadDispatchTest, workerLogReturnsWithoutSplashDelay)
{
    RecordingSplashScreen splash;
    QElapsedTimer elapsed;
    elapsed.start();
    std::thread worker([&] {
        for (int i = 0; i < 5; ++i) {
            Base::Console().log("{}", "Splash dispatch burst");
        }
    });
    worker.join();

    EXPECT_LT(elapsed.elapsed(), 150);
}

TEST_F(SplashScreenThreadDispatchTest, guiThreadLogUpdatesSplashDirectly)
{
    RecordingSplashScreen splash;
    splash.show();
    splash.showMessage(QStringLiteral("before"), Qt::AlignLeft, Qt::black);
    QApplication::processEvents();
    splash.clearPaintThreads();

    const std::string message = "Splash dispatch gui message";
    splash.recordMessage(message);
    Base::Console().log("{}", message);

    EXPECT_EQ(splash.messageThreads, std::vector<QThread*>({QCoreApplication::instance()->thread()}));
    EXPECT_TRUE(splash.paintedOnGuiThreadOnly());
    QApplication::processEvents();
    EXPECT_EQ(splash.messageThreads, std::vector<QThread*>({QCoreApplication::instance()->thread()}));
    EXPECT_TRUE(splash.paintedOnGuiThreadOnly());
}

TEST_F(SplashScreenThreadDispatchTest, queuedMessageIsDroppedAfterSplashDestroyed)
{
    {
        RecordingSplashScreen splash;
        std::thread worker([&] { Base::Console().log("{}", "Splash dispatch late message"); });
        worker.join();
    }

    QApplication::processEvents();
    SUCCEED();
}

}  // namespace

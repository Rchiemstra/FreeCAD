// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QBuffer>
#include <QString>

#include <Gui/private/SingleInstanceLine.h>

TEST(GuiApplicationLinesTest, readsOrdinaryFilenamesWithUtf8CrlfAndTrailingSpaces)
{
    const QString first = QString::fromUtf8("/tmp/Café part.FCStd");
    const QString second = QString::fromUtf8("/tmp/équipe.FCStd ");
    QBuffer buffer;
    buffer.setData(first.toUtf8() + "\r\n" + second.toUtf8() + "\n");
    ASSERT_TRUE(buffer.open(QIODevice::ReadOnly));

    ASSERT_TRUE(buffer.canReadLine());
    EXPECT_EQ(Gui::Internal::readCompleteLine(buffer), first);
    ASSERT_TRUE(buffer.canReadLine());
    EXPECT_EQ(Gui::Internal::readCompleteLine(buffer), second);
    EXPECT_FALSE(buffer.canReadLine());
}

TEST(GuiApplicationLinesTest, keepsPartialFinalLineUntilCompleted)
{
    QBuffer buffer;
    ASSERT_TRUE(buffer.open(QIODevice::ReadWrite));
    ASSERT_GT(buffer.write("/tmp/first.FCStd\n/tmp/sec"), 0);
    ASSERT_TRUE(buffer.seek(0));
    ASSERT_TRUE(buffer.canReadLine());
    EXPECT_EQ(Gui::Internal::readCompleteLine(buffer), QStringLiteral("/tmp/first.FCStd"));
    EXPECT_FALSE(buffer.canReadLine());

    const qint64 partialStart = buffer.pos();
    ASSERT_TRUE(buffer.seek(buffer.size()));
    ASSERT_GT(buffer.write("ond.FCStd\r\n"), 0);
    ASSERT_TRUE(buffer.seek(partialStart));
    ASSERT_TRUE(buffer.canReadLine());
    EXPECT_EQ(Gui::Internal::readCompleteLine(buffer), QStringLiteral("/tmp/second.FCStd"));
    EXPECT_FALSE(buffer.canReadLine());
}

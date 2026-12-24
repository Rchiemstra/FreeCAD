// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Base/Console.h>
#include <Gui/SoftwareRendererWarning.h>
#include <QScopeGuard>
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
    Gui::Internal::SoftwareRendererWarning warning;
    const auto software = QStringLiteral("llvmpipe (LLVM 20.1.2, 256 bits)");
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("offscreen"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("minimal"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("MinimalEGL"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QStringLiteral("hardware"), QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QString {}, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("xcb"), false));
    EXPECT_TRUE(observer.messages.empty());
    EXPECT_TRUE(warning.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(software, QStringLiteral("xcb"), true));
    EXPECT_FALSE(warning.warnIfNeeded(QStringLiteral("softpipe"), QStringLiteral("wayland"), true));
    ASSERT_EQ(observer.messages.size(), 1U);
    EXPECT_NE(observer.messages.front().find(software.toStdString()), std::string::npos);
    EXPECT_NE(observer.messages.front().find("graphics driver"), std::string::npos);
}

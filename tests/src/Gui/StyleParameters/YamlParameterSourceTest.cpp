// SPDX-License-Identifier: LGPL-2.1-or-later
/****************************************************************************
 *                                                                          *
 *   Copyright (c) 2025 Kacper Donat <kacper@kadet.net>                     *
 *                                                                          *
 *   This file is part of FreeCAD.                                          *
 *                                                                          *
 *   FreeCAD is free software: you can redistribute it and/or modify it     *
 *   under the terms of the GNU Lesser General Public License as            *
 *   published by the Free Software Foundation, either version 2.1 of the   *
 *   License, or (at your option) any later version.                        *
 *                                                                          *
 *   FreeCAD is distributed in the hope that it will be useful, but         *
 *   WITHOUT ANY WARRANTY; without even the implied warranty of             *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU       *
 *   Lesser General Public License for more details.                        *
 *                                                                          *
 *   You should have received a copy of the GNU Lesser General Public       *
 *   License along with FreeCAD. If not, see                                *
 *   <https://www.gnu.org/licenses/>.                                       *
 *                                                                          *
 ***************************************************************************/

#include <filesystem>
#include <fstream>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <yaml-cpp/yaml.h>

#include <QApplication>
#include <Base/Interpreter.h>
#include <QDynamicPropertyChangeEvent>
#include <QEventLoop>
#include <QTimer>

#include <Gui/Application.h>
#include <Gui/MainWindow.h>
#include <src/App/InitApplication.h>

#include "../QtApplicationEnvironment.h"
#include <Gui/StyleParameters/ParameterManager.h>
#include <Gui/StyleParameters/Value.h>

#include <src/TempDirectory.h>

#include "ValueMatchers.h"

using namespace Gui::StyleParameters;
using namespace Gui::StyleParameters::Matchers;

// Alias to avoid ambiguity with ParameterGrp::Manager() from Base/Parameter.h.
using StyleParameterManager = Gui::StyleParameters::ParameterManager;

class YamlParameterSourceTest: public ::testing::Test
{
protected:
    tests::TempDirectory tempDir {"fctest"};
    std::filesystem::path tempPath = tempDir.path() / "test_yaml_parameter_source.yaml";

    void TearDown() override
    {
        std::filesystem::remove(tempPath);
    }

    YamlParameterSource loadYaml(const std::string& content)
    {
        std::ofstream out(tempPath);
        out << content;
        out.close();
        return YamlParameterSource(tempPath.string());
    }

    StyleParameterManager managerWith(YamlParameterSource& source)
    {
        StyleParameterManager manager;
        manager.addSource(&source);
        return manager;
    }
};

TEST_F(YamlParameterSourceTest, ScalarStringIsLoadedAsExpression)
{
    auto source = loadYaml("BasePadding: 10px\n");
    const auto param = source.get("BasePadding");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "10px");
}

TEST_F(YamlParameterSourceTest, ScalarColorIsLoadedAsExpression)
{
    auto source = loadYaml("AccentColor: \"#ff0000\"\n");
    const auto param = source.get("AccentColor");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "#ff0000");
}

TEST_F(YamlParameterSourceTest, SequenceBecomesUnnamedTupleExpression)
{
    auto source = loadYaml("Corners: [10px, 20px, 10px, 20px]\n");
    const auto param = source.get("Corners");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "(10px, 20px, 10px, 20px)");
}

TEST_F(YamlParameterSourceTest, BlockSequenceBecomesUnnamedTupleExpression)
{
    auto source = loadYaml(
        "Padding:\n"
        "  - 10px\n"
        "  - 20px\n"
        "  - 5px\n"
        "  - 15px\n"
    );
    const auto param = source.get("Padding");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "(10px, 20px, 5px, 15px)");
}

TEST_F(YamlParameterSourceTest, MapBecomesNamedTupleExpression)
{
    auto source = loadYaml(
        "Insets:\n"
        "  top: 10px\n"
        "  right: 20px\n"
        "  bottom: 5px\n"
        "  left: 15px\n"
    );
    const auto param = source.get("Insets");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "(top: 10px, right: 20px, bottom: 5px, left: 15px)");
}

TEST_F(YamlParameterSourceTest, NestedSequenceBecomesNestedTuple)
{
    auto source = loadYaml(
        "Stops:\n"
        "  - [0, \"#ff0000\"]\n"
        "  - [1, \"#0000ff\"]\n"
    );
    const auto param = source.get("Stops");

    ASSERT_TRUE(param.has_value());
    EXPECT_EQ(param->value, "((0, #ff0000), (1, #0000ff))");
}

TEST_F(YamlParameterSourceTest, SequenceResolvesToTupleValue)
{
    auto source = loadYaml("Padding: [10px, 20px]\n");
    auto manager = managerWith(source);
    const auto result = manager.resolve("Padding");

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->holds<Tuple>());

    const auto& tuple = result->get<Tuple>();
    EXPECT_EQ(tuple.size(), 2);
    EXPECT_EQ(tuple.kind, TupleKind::Generic);
    EXPECT_THAT(tuple, HasNumericElement(0, 10.0));
    EXPECT_THAT(tuple, HasNumericElement(1, 20.0));
}

TEST_F(YamlParameterSourceTest, MapResolvesToNamedTupleValue)
{
    auto source = loadYaml(
        "Insets:\n"
        "  top: 10px\n"
        "  right: 20px\n"
    );
    auto manager = managerWith(source);
    const auto result = manager.resolve("Insets");

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->holds<Tuple>());

    const auto& tuple = result->get<Tuple>();
    EXPECT_EQ(tuple.size(), 2);
    EXPECT_THAT(tuple, HasNumericField("top", 10.0));
    EXPECT_THAT(tuple, HasNumericField("right", 20.0));
}

TEST_F(YamlParameterSourceTest, MixedFileLoadsAllParameters)
{
    auto source = loadYaml(
        "BasePadding: 8px\n"
        "AccentColor: \"#ff0000\"\n"
        "Corners: [4px, 8px, 4px, 8px]\n"
        "Insets:\n"
        "  top: 10px\n"
        "  right: 20px\n"
    );

    const auto all = source.all();
    EXPECT_EQ(all.size(), 4);
    EXPECT_TRUE(source.get("BasePadding").has_value());
    EXPECT_TRUE(source.get("AccentColor").has_value());
    EXPECT_TRUE(source.get("Corners").has_value());
    EXPECT_TRUE(source.get("Insets").has_value());
}

TEST_F(YamlParameterSourceTest, FlushAndReloadPreservesSequenceValue)
{
    auto source = loadYaml("Padding: [10px, 20px]\n");
    source.flush();

    YamlParameterSource reloaded(tempPath.string());
    const auto param = reloaded.get("Padding");

    ASSERT_TRUE(param.has_value());

    // After flush the value is stored as a string expression — semantics are preserved
    auto manager = managerWith(reloaded);
    const auto result = manager.resolve("Padding");
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->holds<Tuple>());
    EXPECT_EQ(result->get<Tuple>().size(), 2);
}

TEST_F(YamlParameterSourceTest, MissingPathClearsParametersAndBecomesFlushTarget)
{
    auto source = loadYaml("Param: 10px\n");
    const auto missing = tempDir.path() / "missing.yaml";
    source.changeFilePath(missing.string());
    EXPECT_TRUE(source.all().empty());
    EXPECT_FALSE(source.get("Param").has_value());
    source.define({.name = "New", .value = "20px"});
    source.flush();
    YamlParameterSource saved(missing.string());
    ASSERT_TRUE(saved.get("New").has_value());
    EXPECT_EQ(saved.get("New")->value, "20px");
}

TEST_F(YamlParameterSourceTest, ReloadAfterDeletionClearsParameters)
{
    auto source = loadYaml("Param: 10px\n");
    std::filesystem::remove(tempPath);
    source.reload();
    EXPECT_TRUE(source.all().empty());
    EXPECT_FALSE(source.get("Param").has_value());
}

TEST_F(YamlParameterSourceTest, InvalidPathChangePreservesParametersAndPath)
{
    auto source = loadYaml("Param: 10px\n");
    const auto invalid = tempDir.path() / "invalid.yaml";
    {
        std::ofstream out(invalid);
        out << "First: 1px\n? [complex, key]\n: value\n";
    }
    EXPECT_THROW(source.changeFilePath(invalid.string()), YAML::Exception);
    ASSERT_TRUE(source.get("Param").has_value());
    EXPECT_EQ(source.get("Param")->value, "10px");
    EXPECT_EQ(source.all().size(), 1);
    source.reload();
    ASSERT_TRUE(source.get("Param").has_value());
    source.flush();
    YamlParameterSource original(tempPath.string());
    EXPECT_TRUE(original.get("Param").has_value());
    EXPECT_THROW(YamlParameterSource(invalid.string()), YAML::Exception);
}

TEST_F(YamlParameterSourceTest, InvalidReloadPreservesParameters)
{
    auto source = loadYaml("Param: 10px\n");
    {
        std::ofstream out(tempPath);
        out << "First: 1px\n? [complex, key]\n: value\n";
    }
    EXPECT_THROW(source.reload(), YAML::Exception);
    ASSERT_TRUE(source.get("Param").has_value());
    EXPECT_EQ(source.get("Param")->value, "10px");
    EXPECT_EQ(source.all().size(), 1);
}

TEST_F(YamlParameterSourceTest, MissingResourceDoesNotBecomeReadOnly)
{
    auto source = loadYaml("Param: 10px\n");
    source.changeFilePath(":/nonexistent/style-parameters-test.yaml");
    EXPECT_TRUE(source.all().empty());
    EXPECT_FALSE(source.get("Param").has_value());
    EXPECT_FALSE(source.metadata.options.testFlag(ParameterSourceOption::ReadOnly));
}

TEST_F(YamlParameterSourceTest, MalformedSyntaxPreservesParametersAndPath)
{
    auto source = loadYaml("Param: 10px\n");
    const auto invalid = tempDir.path() / "malformed.yaml";
    {
        std::ofstream out(invalid);
        out << "Param: [\n";
    }
    EXPECT_THROW(source.changeFilePath(invalid.string()), YAML::Exception);
    ASSERT_TRUE(source.get("Param").has_value());
    EXPECT_EQ(source.get("Param")->value, "10px");
    source.reload();
    source.flush();
    EXPECT_THROW(YamlParameterSource(invalid.string()), YAML::Exception);
    {
        std::ofstream out(tempPath);
        out << "Param: [\n";
    }
    EXPECT_THROW(source.reload(), YAML::Exception);
    ASSERT_TRUE(source.get("Param").has_value());
    EXPECT_EQ(source.get("Param")->value, "10px");
}

TEST_F(YamlParameterSourceTest, InvalidResourcePreservesStateBeforeValidResourceLoad)
{
    auto source = loadYaml("Original: 10px\n");
    EXPECT_THROW(
        source.changeFilePath(":/style-parameters-tests/f108-malformed-resource.yaml"),
        YAML::Exception
    );
    ASSERT_TRUE(source.get("Original").has_value());
    EXPECT_EQ(source.get("Original")->value, "10px");
    EXPECT_EQ(source.all().size(), 1);
    EXPECT_FALSE(source.metadata.options.testFlag(ParameterSourceOption::ReadOnly));
    EXPECT_NO_THROW(source.reload());
    ASSERT_TRUE(source.get("Original").has_value());
    EXPECT_EQ(source.get("Original")->value, "10px");

    source.changeFilePath(":/style-parameters-tests/f108-valid-resource.yaml");
    EXPECT_FALSE(source.get("Original").has_value());
    ASSERT_TRUE(source.get("ResourceParam").has_value());
    EXPECT_EQ(source.get("ResourceParam")->value, "20px");
    EXPECT_EQ(source.all().size(), 1);
    EXPECT_TRUE(source.metadata.options.testFlag(ParameterSourceOption::ReadOnly));
}

namespace
{
class StyleSheetUpdate: public QEventLoop
{
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::DynamicPropertyChange
            && static_cast<QDynamicPropertyChangeEvent*>(event)->propertyName()
                == "fc_currentStyleSheet") {
            quit();
        }
        return false;
    }
};
}  // namespace

TEST_F(YamlParameterSourceTest, ThemeStartupRecoversFromMalformedYaml)
{
    if (!qEnvironmentVariableIsSet("FREECAD_THEME_STARTUP_CHILD")) {
        Gui::Test::ensureGuiApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("YamlParameterSourceTest.ThemeStartupRecoversFromMalformedYaml"),
            QStringLiteral("FREECAD_THEME_STARTUP_CHILD")
        );
        return;
    }

    tests::initApplication();
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/MainWindow"
    );
    std::ofstream(tempPath) << "Param: [";
    preferences->SetASCII("ThemeStyleParametersFile", tempPath.string());
    ASSERT_NO_THROW(Gui::Test::ensureGuiApplication());
    auto* app = Gui::Application::Instance;
    EXPECT_TRUE(app->replaceVariablesInQss(QStringLiteral("@Param")).isEmpty());

    std::ofstream(tempPath) << "Param: 12px\n";
    StyleSheetUpdate update;
    Gui::MainWindow::getInstance()->installEventFilter(&update);
    QTimer::singleShot(5000, &update, [&update] { update.exit(1); });
    preferences->SetASCII("StyleSheet", "theme-startup.qss");
    ASSERT_EQ(update.exec(), 0);
    EXPECT_EQ(app->replaceVariablesInQss(QStringLiteral("@Param")), QStringLiteral("12px"));
}

TEST_F(YamlParameterSourceTest, ThemeReloadKeepsLastValidParameters)
{
    if (!qEnvironmentVariableIsSet("FREECAD_THEME_RELOAD_CHILD")) {
        Gui::Test::ensureGuiApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("YamlParameterSourceTest.ThemeReloadKeepsLastValidParameters"),
            QStringLiteral("FREECAD_THEME_RELOAD_CHILD")
        );
        return;
    }

    tests::initApplication();
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/MainWindow"
    );
    std::ofstream(tempPath) << "Param: 10px\n";
    preferences->SetASCII("ThemeStyleParametersFile", tempPath.string());
    Gui::Test::ensureGuiApplication();
    auto* app = Gui::Application::Instance;
    EXPECT_EQ(app->replaceVariablesInQss(QStringLiteral("@Param")), QStringLiteral("10px"));

    std::ofstream(tempPath) << "Param: [";
    StyleSheetUpdate update;
    Gui::MainWindow::getInstance()->installEventFilter(&update);
    QTimer::singleShot(5000, &update, [&update] { update.exit(1); });
    preferences->SetASCII("StyleSheet", "theme-reload.qss");
    ASSERT_EQ(update.exec(), 0);
    EXPECT_EQ(app->replaceVariablesInQss(QStringLiteral("@Param")), QStringLiteral("10px"));
}

TEST_F(YamlParameterSourceTest, ThemeStartupRejectsRecursiveSequence)
{
    if (!qEnvironmentVariableIsSet("FREECAD_RECURSIVE_SEQUENCE_CHILD")) {
        Gui::Test::ensureGuiApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("YamlParameterSourceTest.ThemeStartupRejectsRecursiveSequence"),
            QStringLiteral("FREECAD_RECURSIVE_SEQUENCE_CHILD")
        );
        return;
    }

    tests::initApplication();
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/MainWindow"
    );
    std::ofstream(tempPath) << "Param: &loop [*loop]\n";
    preferences->SetASCII("ThemeStyleParametersFile", tempPath.string());
    Gui::Test::ensureGuiApplication();
    EXPECT_TRUE(Gui::Application::Instance->replaceVariablesInQss(QStringLiteral("@Param")).isEmpty());
}

TEST_F(YamlParameterSourceTest, ThemePythonSwitchRejectsRecursiveMapping)
{
    if (!qEnvironmentVariableIsSet("FREECAD_RECURSIVE_MAPPING_CHILD")) {
        Gui::Test::ensureGuiApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("YamlParameterSourceTest.ThemePythonSwitchRejectsRecursiveMapping"),
            QStringLiteral("FREECAD_RECURSIVE_MAPPING_CHILD")
        );
        return;
    }

    tests::initApplication();
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/MainWindow"
    );
    std::ofstream(tempPath) << "Param: 17px\n";
    preferences->SetASCII("ThemeStyleParametersFile", tempPath.string());
    Gui::Test::ensureGuiApplication();

    const auto sheet = tempDir.path() / "theme.qss";
    const auto invalid = tempDir.path() / "recursive.yaml";
    std::ofstream(sheet) << "QLabel { padding: @Param; }";
    std::ofstream(invalid) << "Param: &loop {nested: [*loop]}\n";
    StyleSheetUpdate update;
    Gui::MainWindow::getInstance()->installEventFilter(&update);
    QTimer::singleShot(5000, &update, [&update] { update.exit(1); });
    preferences->SetASCII("StyleSheet", sheet.string());
    Base::Interpreter().runString((
        "import FreeCAD\n"
        "FreeCAD.ParamGet('User parameter:BaseApp/Preferences/MainWindow').SetString("
        "'ThemeStyleParametersFile', r'" + invalid.generic_string() + "')"
    ).c_str());
    ASSERT_EQ(update.exec(), 0);
    EXPECT_TRUE(qApp->styleSheet().contains(QStringLiteral("QLabel { padding: 17px; }")));
}

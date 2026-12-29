// SPDX-License-Identifier: LGPL-2.1-or-later

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

#include <Mod/CAM/PathSimulator/AppGL/GCodeParser.h>
#include <Mod/CAM/PathSimulator/AppGL/MillSimulation.h>

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
namespace
{

class ScopedTempDir final
{
public:
    explicit ScopedTempDir(const std::string& prefix)
    {
        static std::atomic<unsigned long long> counter {0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto id = counter.fetch_add(1, std::memory_order_relaxed);
        path = std::filesystem::temp_directory_path()
            / (prefix + std::to_string(stamp) + "_" + std::to_string(id));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    std::filesystem::path writeFile(const std::string& name, const std::string& content) const
    {
        const auto filePath = path / name;
        std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
        out << content;
        out.close();
        EXPECT_TRUE(out.good());
        return filePath;
    }

    std::filesystem::path path;
};

}  // namespace

TEST(GCodeParserTest, ParseReturnsTrueForValidFileAndPopulatesOperations)
{
    ScopedTempDir tempDir("freecad_gcode_parser_valid_");
    const auto gcodeFile = tempDir.writeFile("sample.nc", "G0 X1 Y2 Z3\n");
    const std::string filePath = gcodeFile.string();

    CAMSimulator::GCodeParser parser;
    EXPECT_TRUE(parser.Parse(filePath.c_str()));
    ASSERT_EQ(parser.Operations.size(), 1U);
    EXPECT_EQ(parser.Operations[0].cmd, CAMSimulator::eMoveLiner);
    EXPECT_FLOAT_EQ(parser.Operations[0].x, 1.0F);
    EXPECT_FLOAT_EQ(parser.Operations[0].y, 2.0F);
    EXPECT_FLOAT_EQ(parser.Operations[0].z, 3.0F);
}

TEST(GCodeParserTest, ParseReturnsFalseForMissingFileAndClearsPreviousOperations)
{
    ScopedTempDir tempDir("freecad_gcode_parser_missing_");
    const std::string missingPath = (tempDir.path / "does_not_exist.nc").string();

    CAMSimulator::GCodeParser parser;
    ASSERT_TRUE(parser.AddLine("G1 X5 Y6 Z7"));
    ASSERT_EQ(parser.Operations.size(), 1U);

    EXPECT_FALSE(parser.Parse(missingPath.c_str()));
    EXPECT_TRUE(parser.Operations.empty());
}

TEST(GCodeParserTest, ParseReturnsTrueForEmptyFile)
{
    ScopedTempDir tempDir("freecad_gcode_parser_empty_");
    const auto emptyFile = tempDir.writeFile("empty.nc", "");
    const std::string filePath = emptyFile.string();

    CAMSimulator::GCodeParser parser;
    ASSERT_TRUE(parser.AddLine("G0 X9 Y8 Z7"));
    ASSERT_EQ(parser.Operations.size(), 1U);

    EXPECT_TRUE(parser.Parse(filePath.c_str()));
    EXPECT_TRUE(parser.Operations.empty());
}

TEST(GCodeParserTest, MillSimulationLoadGCodeFilePropagatesParseResult)
{
    ScopedTempDir tempDir("freecad_mill_simulation_gcode_");
    const auto gcodeFile = tempDir.writeFile("two_moves.nc", "G0 X1 Y2 Z3\nG1 X4 Y5 Z6\n");
    const std::string validPath = gcodeFile.string();
    const std::string missingPath = (tempDir.path / "missing.nc").string();

    CAMSimulator::MillSimulation sim;
    EXPECT_TRUE(sim.LoadGCodeFile(validPath.c_str()));
    ASSERT_EQ(sim.mCodeParser.Operations.size(), 2U);
    EXPECT_EQ(sim.mCodeParser.Operations[0].cmd, CAMSimulator::eMoveLiner);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[0].x, 1.0F);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[0].y, 2.0F);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[0].z, 3.0F);
    EXPECT_EQ(sim.mCodeParser.Operations[1].cmd, CAMSimulator::eMoveLiner);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[1].x, 4.0F);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[1].y, 5.0F);
    EXPECT_FLOAT_EQ(sim.mCodeParser.Operations[1].z, 6.0F);

    EXPECT_FALSE(sim.LoadGCodeFile(missingPath.c_str()));
    EXPECT_TRUE(sim.mCodeParser.Operations.empty());
}
// NOLINTEND(cppcoreguidelines-*,readability-*)

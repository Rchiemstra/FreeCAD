// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(__linux__)
# include <algorithm>
# include <chrono>
# include <filesystem>
# include <iterator>
# include <sched.h>
# include <thread>
#endif

#include <BOPAlgo_Options.hxx>
#include <OSD_Parallel.hxx>
#include <OSD_ThreadPool.hxx>
#include <Standard_Version.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>

#include <App/Application.h>
#include <App/Document.h>
#include <src/App/InitApplication.h>

#include "Mod/Part/App/BooleanParallel.h"
#include "Mod/Part/App/FCBRepAlgoAPI_Common.h"
#include "Mod/Part/App/FCBRepAlgoAPI_Cut.h"
#include "Mod/Part/App/FCBRepAlgoAPI_Fuse.h"
#include "Mod/Part/App/FCBRepAlgoAPI_Section.h"
#include "Mod/Part/App/FeaturePartBox.h"
#include "Mod/Part/App/FeaturePartCut.h"
#include "Mod/Part/App/PrimitiveFeature.h"
#include "Mod/Part/App/TopoShape.h"

// Same bound as Part::booleanRunParallel(). See BooleanParallel.h.
#if OCC_VERSION_HEX >= 0x070900
static constexpr bool ExpectBooleanParallel = false;
#else
static constexpr bool ExpectBooleanParallel = true;
#endif

namespace
{

class BooleanParallelTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        savedParallelMode = BOPAlgo_Options::GetParallelMode();
    }

    void TearDown() override
    {
        // setBooleanParallelMode() writes booleanRunParallel(requested), not
        // the observed flag. On OCCT >= 8 that result is always false, so the
        // helper cannot put back a true this process already had. Restore the
        // GetParallelMode() value from SetUp with SetParallelMode directly.
        BOPAlgo_Options::SetParallelMode(savedParallelMode);
    }

    bool savedParallelMode = false;
};

TopoDS_Shape boxAt(double x, double y, double z)
{
    return BRepPrimAPI_MakeBox(gp_Pnt(x, y, z), 10.0, 20.0, 30.0).Shape();
}

#if defined(__linux__)
int currentProcessThreadCount()
{
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        constexpr std::string_view prefix = "Threads:";
        if (line.rfind(prefix, 0) == 0) {
            return std::stoi(line.substr(prefix.size()));
        }
    }
    return -1;
}

std::vector<std::string> currentProcessTaskIds()
{
    std::vector<std::string> tids;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        tids.push_back(entry.path().filename().string());
    }
    std::sort(tids.begin(), tids.end());
    return tids;
}

bool waitForTasksToExit(const std::vector<std::string>& tids, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        bool anyAlive = false;
        for (const auto& tid : tids) {
            std::error_code ec;
            if (std::filesystem::exists(std::filesystem::path("/proc/self/task") / tid, ec)) {
                anyAlive = true;
                break;
            }
        }
        if (!anyAlive) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
#endif

}  // namespace

TEST_F(BooleanParallelTest, helperFollowsOcctVersion)
{
    EXPECT_EQ(Part::booleanRunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(Part::booleanRunParallel(true), ExpectBooleanParallel);
    EXPECT_FALSE(Part::booleanRunParallel(false));
}

TEST_F(BooleanParallelTest, constructorsReportPolicy)
{
    const TopoDS_Shape base = boxAt(0.0, 0.0, 0.0);
    const TopoDS_Shape tool = boxAt(5.0, 5.0, 5.0);
    const gp_Pln plane;

    FCBRepAlgoAPI_Fuse fuseDefault;
    FCBRepAlgoAPI_Fuse fuseShapes(base, tool);
    FCBRepAlgoAPI_Cut cutDefault;
    FCBRepAlgoAPI_Cut cutShapes(base, tool);
    FCBRepAlgoAPI_Common commonDefault;
    FCBRepAlgoAPI_Common commonShapes(base, tool);
    FCBRepAlgoAPI_Section sectionDefault;
    FCBRepAlgoAPI_Section sectionShapes(base, tool, false);
    FCBRepAlgoAPI_Section sectionPlane(base, plane, false);

    EXPECT_EQ(fuseDefault.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(fuseShapes.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(cutDefault.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(cutShapes.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(commonDefault.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(commonShapes.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(sectionDefault.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(sectionShapes.RunParallel(), ExpectBooleanParallel);
    EXPECT_EQ(sectionPlane.RunParallel(), ExpectBooleanParallel);
}

TEST_F(BooleanParallelTest, analyzeLeavesGlobalModeAtPolicy)
{
    // Baseline for this case only. TearDown restores the mode from SetUp.
    Part::setBooleanParallelMode(false);
    Part::TopoShape shape(boxAt(0.0, 0.0, 0.0));
    std::ostringstream report;
    const bool valid = shape.analyze(true, report);
    EXPECT_TRUE(valid) << report.str();
    EXPECT_EQ(BOPAlgo_Options::GetParallelMode(), ExpectBooleanParallel);
}

TEST_F(BooleanParallelTest, usesOcctThreadPoolSizedToAffinity)
{
    EXPECT_TRUE(OSD_Parallel::ToUseOcctThreads());
    EXPECT_EQ(Part::occtThreadPoolSize(16, 2), 2);
    EXPECT_EQ(Part::occtThreadPoolSize(4, 8), 4);
    EXPECT_EQ(Part::occtThreadPoolSize(4, 0), 4);
    EXPECT_EQ(Part::occtThreadPoolSize(0, 0), 1);

#if defined(__linux__)
    cpu_set_t originalMask;
    CPU_ZERO(&originalMask);
    ASSERT_EQ(sched_getaffinity(0, sizeof(originalMask), &originalMask), 0);
    const int originalCount = CPU_COUNT(&originalMask);
    ASSERT_GT(originalCount, 0);

    struct AffinityGuard
    {
        cpu_set_t mask;
        ~AffinityGuard()
        {
            static_cast<void>(sched_setaffinity(0, sizeof(mask), &mask));
            static_cast<void>(Part::configureOcctThreadPool());
        }
    } guard {originalMask};

    const int expectedInitial =
        Part::occtThreadPoolSize(OSD_Parallel::NbLogicalProcessors(), originalCount);
    EXPECT_EQ(OSD_ThreadPool::DefaultPool()->NbThreads(), expectedInitial);
    EXPECT_EQ(Part::configureOcctThreadPool(), expectedInitial);

    if (originalCount >= 2) {
        std::vector<int> cpus;
        for (int cpu = 0; cpu < CPU_SETSIZE && static_cast<int>(cpus.size()) < 2; ++cpu) {
            if (CPU_ISSET(cpu, &originalMask)) {
                cpus.push_back(cpu);
            }
        }
        ASSERT_EQ(cpus.size(), 2u);

        cpu_set_t oneCpu;
        CPU_ZERO(&oneCpu);
        CPU_SET(cpus[0], &oneCpu);
        ASSERT_EQ(sched_setaffinity(0, sizeof(oneCpu), &oneCpu), 0);
        EXPECT_EQ(Part::configureOcctThreadPool(), 1);
        EXPECT_EQ(OSD_ThreadPool::DefaultPool()->NbThreads(), 1);

        cpu_set_t twoCpus;
        CPU_ZERO(&twoCpus);
        CPU_SET(cpus[0], &twoCpus);
        CPU_SET(cpus[1], &twoCpus);
        ASSERT_EQ(sched_setaffinity(0, sizeof(twoCpus), &twoCpus), 0);
        EXPECT_EQ(Part::configureOcctThreadPool(), 2);
        EXPECT_EQ(OSD_ThreadPool::DefaultPool()->NbThreads(), 2);

        // While a Launcher holds the pool, configureOcctThreadPool() must leave
        // the active pool untouched instead of throwing Standard_ProgramError.
        {
            const Handle(OSD_ThreadPool)& pool = OSD_ThreadPool::DefaultPool();
            OSD_ThreadPool::Launcher active(*pool, 2);
            ASSERT_TRUE(pool->IsInUse());
            ASSERT_EQ(sched_setaffinity(0, sizeof(oneCpu), &oneCpu), 0);
            EXPECT_EQ(Part::configureOcctThreadPool(), 2);
            EXPECT_EQ(pool->NbThreads(), 2);
        }

        EXPECT_EQ(Part::configureOcctThreadPool(), 1);
        EXPECT_EQ(OSD_ThreadPool::DefaultPool()->NbThreads(), 1);
    }
#endif
}

TEST_F(BooleanParallelTest, booleanLifecycleUsesOcctPoolWithoutLateThreadGrowth)
{
    EXPECT_TRUE(OSD_Parallel::ToUseOcctThreads());

#if defined(__linux__)
    cpu_set_t originalMask;
    CPU_ZERO(&originalMask);
    ASSERT_EQ(sched_getaffinity(0, sizeof(originalMask), &originalMask), 0);
    struct AffinityGuard
    {
        cpu_set_t mask;
        ~AffinityGuard()
        {
            static_cast<void>(sched_setaffinity(0, sizeof(mask), &mask));
            static_cast<void>(Part::configureOcctThreadPool());
        }
    } guard {originalMask};

    cpu_set_t twoCpus;
    CPU_ZERO(&twoCpus);
    int selected = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE && selected < 2; ++cpu) {
        if (CPU_ISSET(cpu, &originalMask)) {
            CPU_SET(cpu, &twoCpus);
            ++selected;
        }
    }
    ASSERT_GT(selected, 0);
    ASSERT_EQ(sched_setaffinity(0, sizeof(twoCpus), &twoCpus), 0);
    ASSERT_EQ(Part::configureOcctThreadPool(), selected);
#endif

    auto runCutLifecycle = [](const char* prefix) {
#if defined(__linux__)
        const std::vector<std::string> tidsBeforeDoc = currentProcessTaskIds();
#endif
        const std::string name = App::GetApplication().getUniqueDocumentName(prefix);
        auto* doc = App::GetApplication().newDocument(name.c_str(), "testUser");
        ASSERT_NE(doc, nullptr);
#if defined(__linux__)
        const std::vector<std::string> tidsAfterDoc = currentProcessTaskIds();
        std::vector<std::string> docTids;
        std::set_difference(
            tidsAfterDoc.begin(),
            tidsAfterDoc.end(),
            tidsBeforeDoc.begin(),
            tidsBeforeDoc.end(),
            std::back_inserter(docTids));
#endif
        auto* box = doc->addObject<Part::Box>("Box");
        auto* cyl = doc->addObject<Part::Cylinder>("Cyl");
        auto* cut = doc->addObject<Part::Cut>("Cut");
        ASSERT_TRUE(box && cyl && cut);
        box->Length.setValue(12.0);
        box->Width.setValue(8.0);
        box->Height.setValue(5.0);
        cyl->Radius.setValue(2.0);
        cyl->Height.setValue(10.0);
        cut->Base.setValue(box);
        cut->Tool.setValue(cyl);
        doc->recompute();
        EXPECT_FALSE(cut->Shape.getValue().IsNull());
        EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
#if defined(__linux__)
        // On Linux/NPTL, pthread_join() wakes when do_exit()/mm_release()
        // clears CLONE_CHILD_CLEARTID, before release_task() unhashes the task
        // and decrements /proc/self/status Threads:. Wait (bounded) for the
        // joined document-lane task(s) created by newDocument() to finish
        // kernel teardown before sampling /proc/self/status.
        EXPECT_TRUE(waitForTasksToExit(docTids, std::chrono::milliseconds(2000)));
#endif
    };

    runCutLifecycle("OcctPoolWarmup");
#if defined(__linux__)
    const int before = currentProcessThreadCount();
    ASSERT_GT(before, 0);
    for (int i = 0; i < 5; ++i) {
        runCutLifecycle("OcctPoolMeasured");
        EXPECT_EQ(currentProcessThreadCount(), before) << "cycle " << i;
    }
#endif
}

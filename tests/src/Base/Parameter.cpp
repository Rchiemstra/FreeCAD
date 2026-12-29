#include "Base/Color.h"
#include <gtest/gtest.h>
#include <Base/Console.h>
#include <Base/FileInfo.h>
#include <Base/FileLock.h>
#include <Base/Parameter.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <thread>
#include <Base/Tools.h>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
# include <sys/wait.h>
# include <unistd.h>
#endif

namespace Base::Internal
{
BaseExport void setXMLWriteCallbackForTest(void (*callback)(void*), void* context);
}

class FakeObserver: public ParameterGrp::ObserverType
{
public:
    void clearNotifications()
    {
        notify = 0;
    }
    int getCountNotifications() const
    {
        return notify;
    }
    void attachSelf(ParameterGrp::handle hGrp)
    {
        hGrp->Attach(this);
    }
    void detachSelf(ParameterGrp::handle hGrp)
    {
        hGrp->Detach(this);
    }
    void OnChange(ParameterGrp::SubjectType& rCaller, ParameterGrp::MessageType Reason) override
    {
        (void)rCaller;  // Unused
        (void)Reason;   // Unused
        notify++;
    }

private:
    int notify {};
};

class ParameterTest: public ::testing::Test
{
protected:
    ParameterTest()
    {
        fi.setFile(Base::FileInfo::getTempFileName() + ".cfg");
    }

    void SetUp() override
    {
        config = ParameterManager::Create();
    }

    void TearDown() override
    {
        ASSERT_TRUE(config->CheckDocument());
        if (fi.exists()) {
            fi.deleteFile();
        }
    }

    Base::Reference<ParameterManager> getConfig() const
    {
        return config;
    }

    Base::Reference<ParameterManager> getCreateConfig()
    {
        config->CreateDocument();
        return config;
    }

    std::string getFileName() const
    {
        return fi.filePath();
    }

    FakeObserver& getObserver()
    {
        return observer;
    }

private:
    Base::FileInfo fi;
    FakeObserver observer;
    Base::Reference<ParameterManager> config;
};

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
TEST_F(ParameterTest, ConcurrentTreeAccess)
{
    auto cfg = getCreateConfig();
    constexpr int threadCount = 6;
    constexpr int iterations = 10000;
    std::barrier start(threadCount);
    std::atomic<int> failures {0};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < threadCount; ++worker) {
        workers.emplace_back([&, worker] {
            const std::string own = "Worker" + std::to_string(worker);
            start.arrive_and_wait();
            try {
                for (int i = 0; i < iterations; ++i) {
                    auto shared = cfg->GetGroup("Concurrent/Shared");
                    auto distinct = cfg->GetGroup(("Concurrent/" + own).c_str());
                    shared->SetInt("SharedValue", i);
                    const auto value = shared->GetInt("SharedValue", -1);
                    if (value < -1 || value >= iterations) {
                        ++failures;
                    }
                    shared->SetInt(own.c_str(), i);
                    if (shared->GetInt(own.c_str(), -1) != i) {
                        ++failures;
                    }
                    distinct->SetASCII("Text", own.c_str());
                    distinct->SetBool("Flag", i % 2 == 0);
                    if (distinct->GetASCII("Text") != own
                        || distinct->GetBool("Flag") != (i % 2 == 0)) {
                        ++failures;
                    }
                    distinct->GetGroup("Temporary")->SetFloat("Value", i);
                    distinct->RemoveGrp("Temporary");
                    shared->GetIntMap();
                    cfg->GetGroups();
                    shared->RemoveInt("SharedValue");
                    shared->RemoveInt(own.c_str());
                    distinct->RemoveASCII("Text");
                    distinct->RemoveBool("Flag");
                }
                cfg->GetGroup(("Concurrent/" + own).c_str())->SetInt("Completed", iterations);
            }
            catch (...) {
                ++failures;
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    EXPECT_EQ(failures.load(), 0);
    for (int worker = 0; worker < threadCount; ++worker) {
        auto group = cfg->GetGroup(("Concurrent/Worker" + std::to_string(worker)).c_str());
        EXPECT_EQ(group->GetInt("Completed"), iterations);
    }
    EXPECT_TRUE(cfg->CheckDocument());
}

// A GUI observer can wait synchronously for work on a different thread. Keep
// blocked probes alive until the mutator returns so a regression fails, not hangs.
class ParameterCallbackProbe: public ParameterGrp::ObserverType
{
public:
    explicit ParameterCallbackProbe(ParameterGrp* group)
        : group(group)
    {}

    ~ParameterCallbackProbe() override
    {
        for (auto& worker : workers) {
            worker.join();
        }
    }

    void checkUnlocked()
    {
        auto completed = std::make_shared<std::promise<void>>();
        auto ready = completed->get_future();
        workers.emplace_back([this, completed] {
            group->GetInt("Probe");
            completed->set_value();
        });
        EXPECT_EQ(ready.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        ++calls;
    }

    void OnChange(ParameterGrp::SubjectType&, ParameterGrp::MessageType) override
    {
        checkUnlocked();
    }

    int calls {0};

private:
    ParameterGrp::handle group;
    std::vector<std::thread> workers;
};

TEST_F(ParameterTest, NotificationsReleaseTreeLock)
{
    auto cfg = getCreateConfig();
    auto group = cfg->GetGroup("Observed");
    ParameterCallbackProbe legacy(cfg);
    ParameterCallbackProbe modern(cfg);
    group->Attach(&legacy);
    auto connection = cfg->signalParamChanged.connect(
        [&](ParameterGrp*, ParameterGrp::ParamType, const char*, const char*) {
            modern.checkUnlocked();
        });

    auto child = group->GetGroup("Child/Nested");
    group->SetBool("Bool", true);
    const int modernCalls = modern.calls;
    const int legacyCalls = legacy.calls;
    group->SetBool("Bool", true);  // The legacy observer still sees unchanged values.
    EXPECT_EQ(modern.calls, modernCalls);
    EXPECT_EQ(legacy.calls, legacyCalls + 1);
    group->SetASCII("Text", "value");
    group->NotifyAll();
    group->RenameGrp("Child", "Renamed");
    group->RemoveBool("Bool");
    group->RemoveASCII("Text");
    child->SetInt("Int", 42);
    group->RemoveGrp("Renamed");  // Recursive Clear must also unlock before notifying.
    group->Clear(true);

    EXPECT_GT(legacy.calls, 0);
    EXPECT_GT(modern.calls, 0);
    group->Detach(&legacy);
    connection.disconnect();
}

// Model the interval after the last unref and before the destructor gets the
// tree mutex, without actually deleting the manager underneath the test.
TEST_F(ParameterTest, SetASCIITreatsNullAsEmptyText)
{
    const auto cfg = getCreateConfig();
    const auto group = cfg->GetGroup("NullText");
    const char* const noText = nullptr;

    group->SetASCII("New", noText);
    EXPECT_EQ(group->GetASCII("New", "missing"), "");

    group->SetASCII("Existing", "value");
    group->SetASCII("Existing", noText);
    EXPECT_EQ(group->GetASCII("Existing", "missing"), "");
}

TEST_F(ParameterTest, NotificationsSkipManagerTeardown)
{
    getCreateConfig();
    auto manager = ParameterManager::Create();
    manager->CreateDocument();
    auto group = manager->GetGroup("Child");
    int calls = 0;
    auto connection = manager->signalParamChanged.connect(
        [&](ParameterGrp*, ParameterGrp::ParamType, const char*, const char*) {
            ++calls;
            // Rescue the old implementation's resurrected manager so the
            // regression reports a failure instead of deleting it twice.
            manager->ref();
        });
    ASSERT_EQ(manager->getRefCount(), 1);
    manager->unrefNoDelete();
    group->SetInt("DuringTeardown", 42);
    const int remaining = manager->getRefCount();
    if (remaining == 0) {
        manager->ref();
    }
    connection.disconnect();
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(remaining, 0);
}

TEST_F(ParameterTest, ClearPreRemovalHierarchy)
{
    auto cfg = getCreateConfig();
    auto group = cfg->GetGroup("Observed");
    group->GetGroup("Child/Grandchild")->SetInt("Value", 42);
    ParameterCallbackProbe probe(cfg);
    std::vector<std::string> paths;
    std::vector<std::string> valuePaths;
    auto connection = cfg->signalParamChanged.connect(
        [&](ParameterGrp* changed, ParameterGrp::ParamType type, const char* name, const char*) {
            if (type != ParameterGrp::ParamType::FCGroup || name) {
                if (name && std::string(name) == "Value") {
                    valuePaths.push_back(changed->GetPath());
                    ASSERT_NE(changed->Parent(), nullptr);
                    EXPECT_EQ(changed->Parent()->Parent(), group);
                }
                return;
            }
            probe.checkUnlocked();
            // Same ancestor filter as ParameterGrpPy::attach().
            for (auto parent = changed; parent; parent = parent->Parent()) {
                if (parent == group) {
                    paths.push_back(changed->GetPath());
                    break;
                }
            }
            if (changed == group) {
                EXPECT_TRUE(changed->HasGroup("Child"));
            }
            if (changed->GetPath() == "Observed/Child/Grandchild") {
                EXPECT_EQ(changed->GetInt("Value"), 42);
            }
        });
    group->Clear(true);
    connection.disconnect();
    EXPECT_EQ(paths, (std::vector<std::string> {
        "Observed", "Observed/Child", "Observed/Child/Grandchild"}));
    EXPECT_EQ(probe.calls, 3);
    EXPECT_EQ(valuePaths, (std::vector<std::string> {"Observed/Child/Grandchild"}));
    EXPECT_FALSE(group->HasGroup("Child"));
}

TEST_F(ParameterTest, GetGroupsDuringClear)
{
    auto cfg = getCreateConfig();
    auto group = cfg->GetGroup("Observed");
    group->GetGroup("Child");
    bool called = false;
    auto connection = cfg->signalParamChanged.connect(
        [&](ParameterGrp* changed, ParameterGrp::ParamType type, const char* name, const char*) {
            if (changed == group && type == ParameterGrp::ParamType::FCGroup && !name) {
                called = true;
                EXPECT_TRUE(group->GetGroups().empty());
            }
        }
    );
    group->Clear();
    connection.disconnect();
    EXPECT_TRUE(called);
}

TEST_F(ParameterTest, NotificationBatchContinuesAfterException)
{
    auto cfg = getCreateConfig();
    auto group = cfg->GetGroup("Observed");
    class ThrowingObserver: public ParameterGrp::ObserverType
    {
    public:
        void OnChange(ParameterGrp::SubjectType&, ParameterGrp::MessageType) override
        {
            ++calls;
            throw std::logic_error("second callback");
        }
        int calls = 0;
    } legacy;
    group->Attach(&legacy);
    auto connection = cfg->signalParamChanged.connect(
        [](ParameterGrp*, ParameterGrp::ParamType, const char*, const char*) {
            throw std::runtime_error("first callback");
        });
    try {
        group->SetInt("Value", 42);
        ADD_FAILURE() << "The first callback exception must propagate";
    }
    catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "first callback");
    }
    group->Detach(&legacy);
    connection.disconnect();
    EXPECT_EQ(legacy.calls, 1);
    EXPECT_EQ(group->GetInt("Value"), 42);
}

TEST_F(ParameterTest, NotificationBatchDuringUnwind)
{
    auto cfg = getCreateConfig();
    auto group = cfg->GetGroup("Observed");
    FakeObserver legacy;
    group->Attach(&legacy);
    int modernCalls = 0;
    auto connection = cfg->signalParamChanged.connect(
        [&](ParameterGrp*, ParameterGrp::ParamType, const char*, const char*) {
            ++modernCalls;
            throw std::logic_error("callback failure");
        });
    struct SetOnExit
    {
        ParameterGrp::handle group;
        ~SetOnExit()
        {
            group->SetInt("Value", 42);
        }
    };
    try {
        SetOnExit onExit {group};
        throw std::runtime_error("operation failure");
    }
    catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "operation failure");
    }
    group->Detach(&legacy);
    connection.disconnect();
    EXPECT_EQ(modernCalls, 1);
    EXPECT_EQ(legacy.getCountNotifications(), 1);
    EXPECT_EQ(group->GetInt("Value"), 42);
}

TEST_F(ParameterTest, OrphanWarningsReleaseTreeLock)
{
    auto cfg = getCreateConfig();
    auto manager = ParameterManager::Create();
    manager->CreateDocument();
    auto orphan = manager->GetGroup("Orphan");
    manager = nullptr;
    ParameterCallbackProbe probe(cfg);
    class Logger: public Base::ILogger
    {
    public:
        explicit Logger(ParameterCallbackProbe& probe)
            : probe(probe)
        {
            Base::Console().attachObserver(this);
        }
        ~Logger() override
        {
            Base::Console().detachObserver(this);
        }
        void sendLog(const std::string&, const std::string& message, Base::LogStyle,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (message.find("orphan group") != std::string::npos) {
                probe.checkUnlocked();
            }
        }
        ParameterCallbackProbe& probe;
    } logger(probe);
    auto level = Base::Console().getLogLevel("Parameter");
    const int previous = *level;
    *level = FC_LOGLEVEL_LOG;
    orphan->SetASCII("Text", "value");
    orphan->SetInt("Value", 42);
    orphan->GetGroup("Child");
    *level = previous;
    EXPECT_EQ(probe.calls, 3);
}

TEST_F(ParameterTest, SerializationCallbacksReleaseTreeLock)
{
    auto cfg = getCreateConfig();
    cfg->SetInt("Probe", 42);
    ParameterCallbackProbe probe(cfg);
    Base::Internal::setXMLWriteCallbackForTest(
        [](void* context) { static_cast<ParameterCallbackProbe*>(context)->checkUnlocked(); },
        &probe
    );
    Base::ScopeGuard reset([] { Base::Internal::setXMLWriteCallbackForTest(nullptr, nullptr); });
    cfg->SaveDocument(getFileName().c_str());
    EXPECT_GT(probe.calls, 0);
    auto loaded = ParameterManager::Create();
    ASSERT_EQ(loaded->LoadDocument(getFileName().c_str()), 1);
    EXPECT_EQ(loaded->GetInt("Probe"), 42);
}

TEST_F(ParameterTest, TestValid)
{
    auto cfg = getConfig();
    EXPECT_EQ(cfg.isValid(), true);
    EXPECT_EQ(cfg.isNull(), false);
}

TEST_F(ParameterTest, TestIgnoreSave)
{
    auto cfg = getConfig();
    EXPECT_FALSE(cfg->IgnoreSave());

    cfg->SetFileName(getFileName());
    cfg->SetIgnoreSave(true);
    EXPECT_TRUE(cfg->IgnoreSave());
    if (!cfg->IgnoreSave()) {
        cfg->SaveDocument();
    }
    EXPECT_FALSE(Base::FileInfo(getFileName()).exists());

    cfg->SetIgnoreSave(false);
    EXPECT_FALSE(cfg->IgnoreSave());
    if (!cfg->IgnoreSave()) {
        cfg->SaveDocument();
    }
    EXPECT_TRUE(Base::FileInfo(getFileName()).exists());
}

TEST_F(ParameterTest, TestCreate)
{
    auto cfg = getCreateConfig();
    cfg->CheckDocument();
    EXPECT_TRUE(cfg->IsEmpty());
    EXPECT_EQ(cfg->GetGroups().size(), 0);
}

TEST_F(ParameterTest, TestGroup)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");

    EXPECT_FALSE(cfg->IsEmpty());
    EXPECT_TRUE(grp->IsEmpty());

    EXPECT_TRUE(cfg->HasGroup("TopLevelGroup"));
    EXPECT_FALSE(cfg->HasGroup("NonExistentGroup"));

    EXPECT_EQ(cfg->GetGroups().size(), 1);
}

TEST_F(ParameterTest, TestGroupName)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    EXPECT_STREQ(grp->GetGroupName(), "TopLevelGroup");

    auto subGrp = grp->GetGroup("SubGroup");
    EXPECT_STREQ(subGrp->GetGroupName(), "SubGroup");
}

TEST_F(ParameterTest, TestEmptyGroupName)
{
    auto cfg = getCreateConfig();
    EXPECT_THROW(cfg->GetGroup(nullptr), Base::ValueError);
    EXPECT_THROW(cfg->GetGroup(""), Base::ValueError);
    EXPECT_THROW(cfg->GetGroup("///////"), Base::ValueError);
}

TEST_F(ParameterTest, TestGroupNames)
{
    auto cfg = getCreateConfig();
    auto grp1 = cfg->GetGroup(" //  // Sub1// /// Sub2/ ////");
    auto grp2 = cfg->GetGroup("Sub1/Sub2");
    EXPECT_STREQ(grp1->GetGroupName(), "Sub2");
    EXPECT_STREQ(grp2->GetGroupName(), "Sub2");
}

TEST_F(ParameterTest, TestPath)
{
    auto cfg = getCreateConfig();
    auto grp1 = cfg->GetGroup("TopLevelGroup");
    auto sub1 = grp1->GetGroup("Sub1");
    auto sub2 = sub1->GetGroup("Sub2");
    EXPECT_EQ(grp1->GetPath(), "TopLevelGroup");
    EXPECT_EQ(sub1->GetPath(), "TopLevelGroup/Sub1");
    EXPECT_EQ(sub2->GetPath(), "TopLevelGroup/Sub1/Sub2");
}

TEST_F(ParameterTest, TestBool)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    grp->SetBool("Parameter1", false);
    grp->SetBool("AnotherParameter", true);
    EXPECT_EQ(grp->GetBool("Parameter1", true), false);
    EXPECT_EQ(grp->GetBool("Parameter3", true), true);
    EXPECT_EQ(grp->GetBool("Parameter3", false), false);

    EXPECT_TRUE(grp->GetBools("Test").empty());
    EXPECT_EQ(grp->GetBools().size(), 2);
    EXPECT_EQ(grp->GetBools().at(0), false);
    EXPECT_EQ(grp->GetBools().at(1), true);
    const auto values = grp->GetBoolMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Parameter1");
    EXPECT_EQ(values[1].first, "AnotherParameter");

    grp->RemoveBool("Parameter1");
    EXPECT_EQ(grp->GetBools().size(), 1);
}

TEST_F(ParameterTest, TestInt)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    grp->SetInt("Parameter1", -15);
    grp->SetInt("AnotherParameter", 25);
    EXPECT_EQ(grp->GetInt("Parameter1", 2), -15);
    EXPECT_EQ(grp->GetInt("Parameter3", 2), 2);
    EXPECT_EQ(grp->GetInt("Parameter3", 4), 4);

    EXPECT_TRUE(grp->GetInts("Test").empty());
    EXPECT_EQ(grp->GetInts().size(), 2);
    EXPECT_EQ(grp->GetInts().at(0), -15);
    EXPECT_EQ(grp->GetInts().at(1), 25);
    const auto values = grp->GetIntMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Parameter1");
    EXPECT_EQ(values[1].first, "AnotherParameter");

    grp->RemoveInt("Parameter1");
    EXPECT_EQ(grp->GetInts().size(), 1);
}

TEST_F(ParameterTest, TestUnsigned)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    grp->SetUnsigned("Parameter1", 15);
    grp->SetUnsigned("AnotherParameter", 25);
    EXPECT_EQ(grp->GetUnsigned("Parameter1", 2), 15);
    EXPECT_EQ(grp->GetUnsigned("Parameter3", 2), 2);
    EXPECT_EQ(grp->GetUnsigned("Parameter3", 4), 4);

    EXPECT_TRUE(grp->GetUnsigneds("Test").empty());
    EXPECT_EQ(grp->GetUnsigneds().size(), 2);
    EXPECT_EQ(grp->GetUnsigneds().at(0), 15);
    EXPECT_EQ(grp->GetUnsigneds().at(1), 25);
    const auto values = grp->GetUnsignedMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Parameter1");
    EXPECT_EQ(values[1].first, "AnotherParameter");

    grp->RemoveUnsigned("Parameter1");
    EXPECT_EQ(grp->GetUnsigneds().size(), 1);
}

TEST_F(ParameterTest, TestFloat)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    grp->SetFloat("Parameter1", 1.5);
    grp->SetFloat("AnotherParameter", 2.5);
    EXPECT_EQ(grp->GetFloat("Parameter1", 2.0), 1.5);
    EXPECT_EQ(grp->GetFloat("Parameter3", 2.0), 2.0);
    EXPECT_EQ(grp->GetFloat("Parameter3", 4.0), 4.0);

    EXPECT_TRUE(grp->GetFloats("Test").empty());
    EXPECT_EQ(grp->GetFloats().size(), 2);
    EXPECT_EQ(grp->GetFloats().at(0), 1.5);
    EXPECT_EQ(grp->GetFloats().at(1), 2.5);
    const auto values = grp->GetFloatMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Parameter1");
    EXPECT_EQ(values[1].first, "AnotherParameter");

    grp->RemoveFloat("Parameter1");
    EXPECT_EQ(grp->GetFloats().size(), 1);
}

TEST_F(ParameterTest, TestString)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    grp->SetASCII("Parameter1", "Value1");
    grp->SetASCII("AnotherParameter", "Value2");
    EXPECT_EQ(grp->GetASCII("Parameter1", "Value3"), "Value1");
    EXPECT_EQ(grp->GetASCII("Parameter3", "Value3"), "Value3");
    EXPECT_EQ(grp->GetASCII("Parameter3", "Value4"), "Value4");

    EXPECT_TRUE(grp->GetASCIIs("Test").empty());
    EXPECT_EQ(grp->GetASCIIs().size(), 2);
    EXPECT_EQ(grp->GetASCIIs().at(0), "Value1");
    EXPECT_EQ(grp->GetASCIIs().at(1), "Value2");
    const auto values = grp->GetASCIIMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Parameter1");
    EXPECT_EQ(values[1].first, "AnotherParameter");
    EXPECT_EQ(grp->GetAttributeMap(ParameterGrp::ParamType::FCText), values);

    cfg->SaveDocument(getFileName().c_str());
    auto loaded = ParameterManager::Create();
    ASSERT_EQ(loaded->LoadDocument(getFileName().c_str()), 1);
    EXPECT_EQ(loaded->GetGroup("TopLevelGroup")->GetASCIIMap(), values);

    grp->RemoveASCII("Parameter1");
    EXPECT_EQ(grp->GetASCIIs().size(), 1);
}

TEST_F(ParameterTest, TestUTF8String)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    const std::string value = "caf\xC3\xA9";

    grp->SetASCII("Parameter", value);

    EXPECT_EQ(grp->GetASCII("Parameter"), value);
}

TEST_F(ParameterTest, TestColor)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto color1 = Base::Color(1.0, 0.5, 0.3);
    auto color2 = Base::Color(0.0, 0.1, 1.0);
    auto colorNull = Base::Color(1.0, 1.0, 1.0);
    grp->SetColor("Color1", color1);
    grp->SetColor("AnotherColor", color2);
    EXPECT_EQ(grp->GetColor("Color1"), color1);
    EXPECT_EQ(grp->GetColor("AnotherColor"), color2);
    EXPECT_EQ(grp->GetColor("Color3"), colorNull);

    EXPECT_TRUE(grp->GetColors("Test").empty());
    EXPECT_EQ(grp->GetColors().size(), 2);
    EXPECT_EQ(grp->GetColors().at(0), color1);
    EXPECT_EQ(grp->GetColors().at(1), color2);
    const auto values = grp->GetColorMap();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].first, "Color1");
    EXPECT_EQ(values[1].first, "AnotherColor");

    grp->RemoveColor("Color1");
    EXPECT_EQ(grp->GetColors().size(), 1);
}

TEST_F(ParameterTest, TestCopy)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto sub2 = grp->GetGroup("Sub1/Sub2");
    sub2->SetFloat("Parameter", 1.5);

    auto sub3 = grp->GetGroup("Sub3");
    sub3->SetFloat("AnotherParameter", 2.5);
    sub2->copyTo(sub3);

    EXPECT_TRUE(sub3->GetFloats("Test").empty());
    EXPECT_EQ(sub3->GetFloats().size(), 1);
    EXPECT_EQ(sub3->GetFloats().at(0), 1.5);
    EXPECT_EQ(sub3->GetFloat("Parameter"), 1.5);

    // Test that old parameter has been removed
    EXPECT_TRUE(sub3->GetFloats("AnotherParameter").empty());
}

TEST_F(ParameterTest, TestInsert)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto sub2 = grp->GetGroup("Sub1/Sub2");
    sub2->SetFloat("Parameter1", 1.5);
    sub2->SetFloat("Parameter2", 0.5);
    sub2->SetFloat("AnotherParameter1", 3.5);

    auto sub3 = grp->GetGroup("Sub3");
    sub3->SetFloat("AnotherParameter1", 2.5);
    sub3->SetFloat("AnotherParameter2", 3.5);
    sub2->insertTo(sub3);

    EXPECT_EQ(sub3->GetFloats().size(), 4);
    EXPECT_EQ(sub3->GetFloats("AnotherParameter1").size(), 1);
    EXPECT_EQ(sub3->GetFloats("AnotherParameter2").size(), 1);

    // Existing parameter has been replaced
    EXPECT_EQ(sub3->GetFloat("AnotherParameter1"), 3.5);

    // Existing parameter has not changed
    EXPECT_EQ(sub3->GetFloat("AnotherParameter2"), 3.5);

    // Copied values are added
    EXPECT_EQ(sub3->GetFloat("Parameter1"), 1.5);
    EXPECT_EQ(sub3->GetFloat("Parameter2"), 0.5);
}

TEST_F(ParameterTest, TestRevert)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto sub1 = grp->GetGroup("Sub1/Sub/Sub");
    sub1->SetFloat("Float", 1.5);
    sub1->SetInt("Int", 1);

    auto sub2 = grp->GetGroup("Sub2/Sub/Sub");
    sub2->SetFloat("Float", 1.5);

    grp->GetGroup("Sub1")->revert(grp->GetGroup("Sub2"));

    EXPECT_EQ(sub1->GetFloat("Float", 0.0), 0.0);
    EXPECT_EQ(sub1->GetFloat("Float", 2.0), 2.0);
    EXPECT_EQ(sub2->GetFloat("Float", 2.0), 1.5);
    EXPECT_EQ(sub1->GetInt("Int", 0), 1);
    EXPECT_EQ(sub2->GetInt("Int", 0), 0);
}

TEST_F(ParameterTest, TestRemoveGroup)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto sub1 = grp->GetGroup("Sub1");
    auto sub2 = sub1->GetGroup("Sub2/Sub/Sub");
    sub2->SetFloat("Float", 1.5);
    sub1->RemoveGrp("Sub2");
    sub2->SetInt("Int", 2);
    EXPECT_EQ(sub2->GetInt("Int", 0), 2);
    EXPECT_EQ(sub2->GetInt("Int", 1), 2);
    EXPECT_EQ(sub2->GetFloat("Float", 1.0), 1.0);
}

TEST_F(ParameterTest, TestRenameGroup)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup");
    auto sub1 = grp->GetGroup("Sub1");
    auto sub2 = sub1->GetGroup("Sub2/Sub/Sub");
    sub2->SetFloat("Float", 1.5);
    sub1->RenameGrp("Sub2", "Sub3");
    EXPECT_TRUE(sub1->HasGroup("Sub3"));
    EXPECT_FALSE(sub1->HasGroup("Sub2"));
    sub2->SetInt("Int", 2);
    EXPECT_EQ(sub2->GetInt("Int", 0), 2);
    EXPECT_EQ(sub2->GetInt("Int", 1), 2);
    EXPECT_EQ(sub2->GetFloat("Float", 1.0), 1.5);
}

TEST_F(ParameterTest, TestSaveRestoreRef)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetFloat("Float", 1.0);
    grp->SetInt("Int", -42);
    grp->SetColor("Color", Base::Color(1.0, 0.5, 0.3));
    grp->SetUnsigned("Unsigned", 42);
    grp->SetASCII("String", "param");
    cfg->CheckDocument();

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    cfg->importFrom(fn.c_str());
    auto grp2 = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    EXPECT_EQ(grp, grp2);
    EXPECT_EQ(grp->GetFloat("Float"), 1.0);
    EXPECT_EQ(grp->GetInt("Int"), -42);
    EXPECT_EQ(grp->GetColor("Color"), Base::Color(1.0, 0.5, 0.3));
    EXPECT_EQ(grp->GetUnsigned("Unsigned"), 42);
    EXPECT_EQ(grp->GetASCII("String"), "param");

    grp2->SetFloat("Float", 2.0);
    cfg->exportTo(fn.c_str());
}

TEST_F(ParameterTest, TestSaveRestoreNoRef)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetFloat("Float", 1.0);
    grp = nullptr;
    cfg->CheckDocument();

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    cfg->importFrom(fn.c_str());
    auto grp2 = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    EXPECT_NE(grp, grp2);
    EXPECT_EQ(grp2->GetFloat("Float"), 1.0);

    grp2->SetFloat("Float", 2.0);
    cfg->exportTo(fn.c_str());
}

TEST_F(ParameterTest, TestClear)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetASCII("String", "str");
    auto subGrp = grp->GetGroup("Sub");
    subGrp->SetUnsigned("Value", 41);
    grp->Clear();

    // Group is still referenced, not deleted
    EXPECT_TRUE(grp->HasGroup("Sub"));
    EXPECT_EQ(grp->GetASCII("String", "default"), "default");
    EXPECT_EQ(subGrp->GetUnsigned("Value", 1), 1);

    // Remove reference
    subGrp = nullptr;

    // No reference, group is deleted
    grp->Clear();
    EXPECT_FALSE(grp->HasGroup("Sub"));
}

TEST_F(ParameterTest, TestGetSetAttribute)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    auto grp2 = grp->GetGroup("SubGrp");

    // SetAttribute on a group renames it
    grp->SetAttribute(ParameterGrp::ParamType::FCGroup, "SubGrp", "SubGrp2");
    EXPECT_TRUE(grp->HasGroup("SubGrp2"));
    std::string value;
    grp->GetAttribute(ParameterGrp::ParamType::FCGroup, "SubGrp2", value, "default");
    EXPECT_EQ(value, "");
    EXPECT_FALSE(grp->HasGroup("SubGrp"));

    auto mapGrp = grp->GetAttributeMap(ParameterGrp::ParamType::FCGroup);
    EXPECT_EQ(mapGrp.size(), 1);
    EXPECT_EQ(mapGrp[0].first, "SubGrp2");
    EXPECT_EQ(mapGrp[0].second, "");

    grp->SetAttribute(ParameterGrp::ParamType::FCText, "String1", "myString");
    EXPECT_EQ(grp->GetASCII("String1"), "myString");
    grp->GetAttribute(ParameterGrp::ParamType::FCText, "String1", value, "default");
    EXPECT_EQ(value, "myString");

    auto mapStr = grp->GetAttributeMap(ParameterGrp::ParamType::FCText);
    EXPECT_EQ(mapStr.size(), 1);
    EXPECT_EQ(mapStr[0].first, "String1");
    EXPECT_EQ(mapStr[0].second, "myString");

    grp->RemoveAttribute(ParameterGrp::ParamType::FCText, "String1");
    grp->GetAttribute(ParameterGrp::ParamType::FCText, "String1", value, "default");
    EXPECT_EQ(value, "default");

    grp->SetAttribute(ParameterGrp::ParamType::FCFloat, "Float", "1.0");
    EXPECT_EQ(grp->GetFloat("Float"), 1.0);
    grp->GetAttribute(ParameterGrp::ParamType::FCFloat, "Float", value, "default");
    EXPECT_EQ(value, "1.0");

    auto mapFloat = grp->GetAttributeMap(ParameterGrp::ParamType::FCFloat);
    EXPECT_EQ(mapFloat.size(), 1);
    EXPECT_EQ(mapFloat[0].first, "Float");
    EXPECT_EQ(mapFloat[0].second, "1.0");
}

TEST_F(ParameterTest, TestGetParameterNames)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");

    grp->SetASCII("String", "test");
    grp->SetFloat("Float", 1.0);
    auto names = grp->GetParameterNames();
    EXPECT_EQ(names.size(), 2);
    EXPECT_EQ(names[0].first, ParameterGrp::ParamType::FCText);
    EXPECT_EQ(names[0].second, "String");
    EXPECT_EQ(names[1].first, ParameterGrp::ParamType::FCFloat);
    EXPECT_EQ(names[1].second, "Float");
}

TEST_F(ParameterTest, TestGroupRef)
{
    auto cfg = getCreateConfig();
    cfg->GetGroup("TopLevelGroup");

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    // keep reference to prevent the deletion of the group node
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetInt("Int", 3);
    cfg->importFrom(fn.c_str());
    auto top = cfg->GetGroup("TopLevelGroup");
    EXPECT_TRUE(top->HasGroup("Sub1"));

    // Content of the group was reset
    EXPECT_EQ(grp->GetInt("Int", 0), 0);
}

TEST_F(ParameterTest, TestGroupNoRef)
{
    auto cfg = getCreateConfig();
    cfg->GetGroup("TopLevelGroup");

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    // nullify reference to delete the group node
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetInt("Int", 42);
    grp = nullptr;

    cfg->importFrom(fn.c_str());
    auto top = cfg->GetGroup("TopLevelGroup");
    EXPECT_FALSE(top->HasGroup("Sub1"));
    EXPECT_EQ(top->GetInt("Int", 0), 0);
}

TEST_F(ParameterTest, TestObserverRef)
{
    auto cfg = getCreateConfig();
    cfg->GetGroup("TopLevelGroup");

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");

    auto& obs = getObserver();
    obs.attachSelf(grp);

    grp->SetFloat("Float", 1.0);

    EXPECT_EQ(obs.getCountNotifications(), 1);
    obs.clearNotifications();

    cfg->importFrom(fn.c_str());

    grp->SetFloat("Float", 2.0);
    EXPECT_EQ(obs.getCountNotifications(), 3);
    obs.clearNotifications();

    grp->ClearObserver();
    grp->SetFloat("Float", 2.0);
    EXPECT_EQ(obs.getCountNotifications(), 0);

    obs.detachSelf(grp);
}

TEST_F(ParameterTest, TestNotifyAll)
{
    auto cfg = getCreateConfig();
    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp->SetASCII("String", "str");
    grp->SetFloat("Float", 2.0);

    auto& obs = getObserver();
    obs.attachSelf(grp);
    grp->NotifyAll();
    EXPECT_EQ(obs.getCountNotifications(), 2);

    obs.detachSelf(grp);
}

TEST_F(ParameterTest, TestObserverNoRef)
{
    auto cfg = getCreateConfig();
    cfg->GetGroup("TopLevelGroup");

    std::string fn = getFileName();
    cfg->exportTo(fn.c_str());

    auto grp = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");

    auto& obs = getObserver();
    obs.attachSelf(grp);
    grp = nullptr;

    cfg->importFrom(fn.c_str());

    auto grp2 = cfg->GetGroup("TopLevelGroup/Sub1/Sub2");
    grp2->SetFloat("Float", 2.0);
    EXPECT_EQ(obs.getCountNotifications(), 1);
}

TEST_F(ParameterTest, TestLockFile)
{
    getCreateConfig();

#if defined(__EMSCRIPTEN__)
    GTEST_SKIP() << "File locking is a no-op in Emscripten/WASM (single-process).";
#endif

    std::string fn = getFileName();
    fn.append(".lock");

    // tryLock(std::chrono::milliseconds::zero()) should still attempt the lock once (no polling)
    // and succeed when available.
    Base::FileLock lockFile1(fn);
    ASSERT_TRUE(lockFile1.tryLock(std::chrono::milliseconds::zero()));
    EXPECT_TRUE(lockFile1.isLocked());

#if defined(_WIN32)
    // Windows file locks are per-handle, so another handle in the same process conflicts.
    Base::FileLock lockFile2(fn);
    EXPECT_FALSE(lockFile2.tryLock(std::chrono::milliseconds::zero()));
    EXPECT_FALSE(lockFile2.isLocked());
    EXPECT_EQ(lockFile2.lastFailure(), Base::FileLock::Failure::Contended);

    lockFile1.unlock();
    ASSERT_TRUE(lockFile2.tryLock(std::chrono::milliseconds::zero()));
    lockFile2.unlock();
#else
    // POSIX fcntl locks are per-process, so we normally test contention via a separate process.
    //
    // macOS differs here (locks can be inherited across fork), which makes it hard to test
    // contention without launching an unrelated helper process. We still validate
    // tryLock(std::chrono::milliseconds::zero()) and that unlock() releases the lock.
# if defined(__APPLE__)
    lockFile1.unlock();

    Base::FileLock lockFile2(fn);
    ASSERT_TRUE(lockFile2.tryLock(std::chrono::milliseconds::zero()));
    lockFile2.unlock();
# else
    const pid_t pid = fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        Base::FileLock lockFile2(fn);
        if (lockFile2.tryLock(std::chrono::milliseconds::zero())) {
            _exit(1);
        }
        _exit(lockFile2.lastFailure() == Base::FileLock::Failure::Contended ? 0 : 2);
    }

    int status = 0;
    ASSERT_NE(waitpid(pid, &status, 0), -1);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(0, WEXITSTATUS(status));

    lockFile1.unlock();
    Base::FileLock lockFile3(fn);
    ASSERT_TRUE(lockFile3.tryLock(std::chrono::milliseconds::zero()));
    lockFile3.unlock();
# endif
#endif

    // Best-effort cleanup to avoid leaving lock files behind.
    std::error_code ec;
    (void)std::filesystem::remove(std::filesystem::path(fn), ec);
}

TEST_F(ParameterTest, TestNoLockFileLeftBehind)  // NOLINT
{
#if defined(__EMSCRIPTEN__)
    GTEST_SKIP() << "File locking is a no-op in Emscripten/WASM (single-process).";
#endif

    namespace fs = std::filesystem;
    const auto directory = Base::FileInfo::stringToPath(Base::FileInfo::getTempFileName() + "-éêâô");
    fs::create_directories(directory);
    const std::string filename = "prefs-éçàè.cfg";
    const auto document = directory / Base::FileInfo::stringToPath(filename);
    const auto lockBesideDocument = directory / Base::FileInfo::stringToPath(filename + ".lock");
    const auto lockInTempDir = Base::FileInfo::stringToPath(
        Base::FileInfo::getTempPath() + filename + ".lock"
    );
    std::error_code ec;
    (void)fs::remove(lockInTempDir, ec);

    const auto config = getCreateConfig();
    config->GetGroup("Group")->SetInt("Int", 42);
    config->SaveDocument(Base::FileInfo::pathToString(document).c_str());
    ASSERT_TRUE(fs::exists(document));
    EXPECT_FALSE(fs::exists(lockBesideDocument));
    EXPECT_FALSE(fs::exists(lockInTempDir));

    const auto loaded = ParameterManager::Create();
    EXPECT_EQ(loaded->LoadDocument(Base::FileInfo::pathToString(document).c_str()), 1);
    EXPECT_EQ(loaded->GetGroup("Group")->GetInt("Int"), 42);
    EXPECT_FALSE(loaded->IgnoreSave());
    EXPECT_FALSE(fs::exists(lockBesideDocument));
    EXPECT_FALSE(fs::exists(lockInTempDir));

    (void)std::filesystem::remove_all(directory, ec);
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
TEST_F(ParameterTest, TestLoadDocumentFromUnwritableDirectory)
{
    const auto cfg = getCreateConfig();

    if (geteuid() == 0) {
        GTEST_SKIP() << "Directory permissions do not restrict root.";
    }

    namespace fs = std::filesystem;
    const fs::path directory(Base::FileInfo::getTempFileName());
    fs::create_directories(directory);
    const fs::path document = directory / "prefs.cfg";

    cfg->GetGroup("Group")->SetInt("Int", 7);
    cfg->SaveDocument(Base::FileInfo::pathToString(document).c_str());
    fs::permissions(directory, fs::perms::owner_read | fs::perms::owner_exec);

    const auto loaded = ParameterManager::Create();
    EXPECT_EQ(loaded->LoadDocument(Base::FileInfo::pathToString(document).c_str()), 1);
    EXPECT_EQ(loaded->GetGroup("Group")->GetInt("Int"), 7);
    EXPECT_FALSE(loaded->IgnoreSave());
    EXPECT_FALSE(fs::exists(directory / "prefs.cfg.lock"));

    fs::permissions(directory, fs::perms::owner_all);
    std::error_code ec;
    (void)fs::remove_all(directory, ec);
}
#endif

// NOLINTEND(cppcoreguidelines-*,readability-*)

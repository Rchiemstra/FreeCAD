// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <QCryptographicHash>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>

#define BOOST_DLL_USE_STD_FS
#include <boost/dll/runtime_symbol_info.hpp>

#include <App/Application.h>
#include <App/BackupPolicy.h>
#include <App/CollaborationRegistry.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentLifetimeSnapshot.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentFileWriter.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectPy.h>
#include <App/DocumentObjectGroup.h>
#include <App/DocumentRevisionIndex.h>
#include <App/FeatureTest.h>
#include <App/MutationClassification.h>
#include <App/MutationKind.h>
#include <App/PropertyLinks.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/RecomputeHandle.h>
#include <App/RecoverySnapshot.h>
#include <App/ScopedDocumentMutation.h>
#include <App/Transactions.h>
#include <Base/Console.h>
#include <Base/ConsoleObserver.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Parameter.h>
#include <Base/Reader.h>
#include <src/App/InitApplication.h>
#include <src/Gui/MainThreadHooks.h>
#include <src/TimeScale.h>

namespace App::Internal
{
class DocumentCollaborationConcurrencyTestAccess
{
public:
    static std::recursive_mutex& commitMutex(Document& document) noexcept
    {
        return document.collaborationCommitMutex();
    }
};

void setPostLifecycleAdmissionHookForTesting(void (*hook)());
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace App::Internal
{
class CollaborationRegistryTestAccess
{
public:
    using CloseTarget = CollaborationRegistry::DocumentCloseTarget;
    static auto prepareCloses(CollaborationRegistry& registry, std::span<const CloseTarget> targets)
    {
        return registry.prepareDocumentCloses(targets);
    }

    static auto prepareOne(CollaborationRegistry& registry, const Document& document)
    {
        return registry.prepareDocumentClose(document);
    }

    template<typename Prepared>
    static auto completeClose(CollaborationRegistry& registry, const Document& doc, const Prepared& prepared)
    {
        return registry.completePreparedDocumentClose(doc, prepared);
    }

    static std::size_t reservedSlots(CollaborationRegistry& registry)
    {
        std::lock_guard lock(registry._mutex);
        return static_cast<std::size_t>(std::count(registry._tombstoneOrder.begin(), registry._tombstoneOrder.end(), 0));
    }

    static void setTombstonePreparationHook(void (*hook)())
    {
        CollaborationRegistry::_tombstonePreparationTestHook.store(
            hook, std::memory_order_release);
    }
};
}  // namespace App::Internal
#endif

namespace
{

using App::DocumentRevision;
using App::DocumentRevisionKey;

class DocumentSaveToFileAbiProbe: public App::Document
{
public:
    using LegacySignature = bool (App::Document::*)(const char*) const;
    using App::Document::saveToFile;

    static LegacySignature legacyMember()
    {
        return static_cast<LegacySignature>(
            &DocumentSaveToFileAbiProbe::saveToFile);
    }
};

class DocumentSaveAsWithOutcomeAbiProbe: public App::Document
{
public:
    using LegacySignature = App::DocumentSaveOutcome (App::Document::*)(const char*, bool);
    using App::Document::saveAsWithOutcome;

    static LegacySignature legacyMember()
    {
        return static_cast<LegacySignature>(
            &DocumentSaveAsWithOutcomeAbiProbe::saveAsWithOutcome);
    }
};

class CloseDestructionProbeFeature final: public App::FeatureTest
{
public:
    ~CloseDestructionProbeFeature() override
    {
        if (destroyed) {
            *destroyed = true;
        }
    }

    bool* destroyed {nullptr};
};

class DestructionCountProbeFeature final: public App::FeatureTest
{
public:
    ~DestructionCountProbeFeature() override
    {
        if (destructions) {
            ++*destructions;
        }
        if (destroyStatus) {
            *destroyStatus = testStatus(App::ObjectStatus::Destroy);
        }
    }

    int* destructions {nullptr};
    bool* destroyStatus {nullptr};
};

class ThrowOnArmedCopy
{
public:
    explicit ThrowOnArmedCopy(std::shared_ptr<std::atomic<bool>> armed)
        : armed(std::move(armed))
    {}

    ThrowOnArmedCopy(const ThrowOnArmedCopy& other)
        : armed(other.armed)
    {
        if (armed->load(std::memory_order_acquire)) {
            throw std::bad_alloc();
        }
    }

    ThrowOnArmedCopy(ThrowOnArmedCopy&&) noexcept = default;

    void operator()(const App::Document&) const {}

private:
    std::shared_ptr<std::atomic<bool>> armed;
};

class ReentrantSignalCopy
{
public:
    using Signal = fastsignals::signal<void(const App::Document&)>;

    ReentrantSignalCopy(
        Signal* signal,
        std::shared_ptr<std::atomic<bool>> armed,
        std::shared_ptr<std::atomic<bool>> reentered)
        : signal(signal)
        , armed(std::move(armed))
        , reentered(std::move(reentered))
    {}

    ReentrantSignalCopy(const ReentrantSignalCopy& other)
        : signal(other.signal)
        , armed(other.armed)
        , reentered(other.reentered)
    {
        if (!armed->load(std::memory_order_acquire)) {
            return;
        }
        static_cast<void>(signal->num_slots());
        auto transient = signal->connect([](const App::Document&) {});
        transient.disconnect();
        reentered->store(true, std::memory_order_release);
    }

    ReentrantSignalCopy(ReentrantSignalCopy&&) noexcept = default;

    void operator()(const App::Document&) const {}

private:
    Signal* signal;
    std::shared_ptr<std::atomic<bool>> armed;
    std::shared_ptr<std::atomic<bool>> reentered;
};

class ThrowOnArmedOutcomeCopy
{
public:
    explicit ThrowOnArmedOutcomeCopy(std::shared_ptr<std::atomic<bool>> armed)
        : armed(std::move(armed))
    {}

    ThrowOnArmedOutcomeCopy(const ThrowOnArmedOutcomeCopy& other)
        : armed(other.armed)
    {
        if (armed->load(std::memory_order_acquire)) {
            throw std::bad_alloc();
        }
    }

    ThrowOnArmedOutcomeCopy(ThrowOnArmedOutcomeCopy&&) noexcept = default;

    void operator()(const App::Document&, const App::DocumentSaveOutcome&) const {}

private:
    std::shared_ptr<std::atomic<bool>> armed;
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
int batchTombstoneReservations = 0;
void failSecondBatchTombstoneReservation()
{
    if (++batchTombstoneReservations == 2) {
        throw std::bad_alloc();
    }
}

void throwTombstonePreparationAllocationFailure()
{
    throw std::bad_alloc();
}

struct NonStandardClosePreparationFailure {};

void throwNonStandardClosePreparationFailure()
{
    throw NonStandardClosePreparationFailure {};
}

class TombstonePreparationHookReset
{
public:
    ~TombstonePreparationHookReset()
    {
        App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(nullptr);
    }
};
#endif

static_assert(std::is_same_v<
              decltype(DocumentSaveToFileAbiProbe::legacyMember()),
              DocumentSaveToFileAbiProbe::LegacySignature>);
static_assert(std::is_same_v<
              decltype(DocumentSaveAsWithOutcomeAbiProbe::legacyMember()),
              DocumentSaveAsWithOutcomeAbiProbe::LegacySignature>);

TEST(DocumentAbiCompatibility, exposesExactLegacySaveToFileMemberSignature)
{
    EXPECT_TRUE(DocumentSaveToFileAbiProbe::legacyMember() != nullptr);
}

TEST(DocumentAbiCompatibility, exposesExactTwoArgumentSaveAsOutcomeMemberSignature)
{
    EXPECT_TRUE(DocumentSaveAsWithOutcomeAbiProbe::legacyMember() != nullptr);
}

const DocumentRevisionKey& wildcardKey()
{
    static const auto key = DocumentRevisionKey::unknownModelMutation();
    return key;
}

struct ReviewedDelegation
{
    std::string_view key;
    std::string_view requiredEvidence;
    std::size_t expectedCount;
};

struct ExpectedMutatorInventory
{
    std::string_view filename;
    std::string_view category;
    std::size_t expectedCount;
};

// These are wrappers, rejected setters, attachment helpers, or metadata-only configuration.
// Storage writers are intentionally absent: they must bracket, publish, or reject themselves.
constexpr std::array reviewedDelegations {
    // Retirement queues an already removed property; schema removal owns the receipt.
    ReviewedDelegation {"Property.cpp:PropertyCleaner::add", "removedProperties.push_back(prop)", 1},
    // Only deletes properties that were removed before; it changes no property value.
    ReviewedDelegation {"Property.cpp:Property::deleteDestroyed", "PropertyCleaner guard(nullptr)", 1},
    ReviewedDelegation {"Property.cpp:Property::setContainer", "this->father = father", 1},
    ReviewedDelegation {"Property.cpp:Property::setPathValue", "path.setValue", 1},
    ReviewedDelegation {"Property.cpp:Property::setReadOnly", "setStatus(", 1},
    ReviewedDelegation {"Property.cpp:Property::setStatus", "setStatusValue(", 1},
    ReviewedDelegation {
        "PropertyContainer.cpp:PropertyContainer::setPropertyStatus",
        "classifyMutation(input)",
        1
    },
    ReviewedDelegation {
        "PropertyContainerPyImp.cpp:PropertyContainerPy::setEditorMode",
        "setStatusValue(",
        1
    },
    ReviewedDelegation {
        "PropertyContainerPyImp.cpp:PropertyContainerPy::setPropertyStatus",
        "setStatusValue(",
        1
    },
    ReviewedDelegation {
        "PropertyContainerPyImp.cpp:PropertyContainerPy::setGroupOfProperty",
        "changeDynamicProperty(",
        1
    },
    ReviewedDelegation {
        "PropertyContainerPyImp.cpp:PropertyContainerPy::setDocumentationOfProperty",
        "changeDynamicProperty(",
        1
    },
    ReviewedDelegation {
        "PropertyContainerPyImp.cpp:PropertyContainerPy::setCustomAttributes",
        "setPyObject(",
        1
    },
    ReviewedDelegation {
        "PropertyExpressionEngine.cpp:PropertyExpressionEngine::setPyObject",
        "throw Base::RuntimeError",
        1
    },
    ReviewedDelegation {
        "PropertyExpressionEngine.cpp:PropertyExpressionEngine::setExpressions",
        "AtomicPropertyChange signaller(*this)",
        1
    },
    ReviewedDelegation {"PropertyFile.cpp:PropertyFileIncluded::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyFile.cpp:PropertyFileIncluded::setFilter", "filter =", 1},
    ReviewedDelegation {"PropertyFile.cpp:PropertyFile::setFilter", "filter =", 1},
    ReviewedDelegation {"PropertyFile.cpp:PropertyFile::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyVector::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyVectorList::setValue", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyMatrix::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyPlacement::setValueIfChanged", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyPlacement::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyPlacement::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyRotation::setValueIfChanged", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyRotation::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyGeo.cpp:PropertyRotation::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkBase::setAllowExternal", "setFlag(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkBase::setSilentRestore", "setFlag(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkBase::setReturnNewElement", "setFlag(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLink::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkList::setPyValues", "inherited::setPyValues(values, indices)", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLink::resetLink", "resetLinkNoNotify()", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSub::setSyncSubObject", "_Flags.set", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSub::setValue", "setValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSub::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSubList::setSyncSubObject", "_Flags.set", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSubList::setValues", "setValues(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSubList::setSubListValues", "setValues(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyLinkSubList::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setSyncSubObject", "_Flags.set", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setSubName", "setSubValues(", 1},
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLink::setSubValues",
        "setSubValuesNoNotify(",
        1
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLink::setSubValuesNoNotify",
        "_SubList =",
        1
    },
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setValue", "setValue(", 3},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setValue", "setResolvedValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLink::setAllowPartial", "setFlag(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkSubList::setSyncSubObject", "_Flags.set", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkSubList::setValue", "setValues(", 2},
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLinkSubList::setValues",
        "setValues(std::move(values))",
        2
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLinkSubList::setValues",
        "setValues(std::map",
        1
    },
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkSubList::setSubListValues", "setValues(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkSubList::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkSubList::setAllowPartial", "setFlag(", 1},
    ReviewedDelegation {"PropertyLinks.cpp:PropertyXLinkList::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyInteger::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyPath::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyEnumeration::setEnums", "setEnumVector(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyEnumeration::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyEnumeration::setPyPathValue", "setPyObject(", 1},
    ReviewedDelegation {
        "PropertyStandard.cpp:PropertyIntegerConstraint::setConstraints",
        "_ConstStruct =",
        1
    },
    ReviewedDelegation {"PropertyStandard.cpp:PropertyIntegerSet::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyIntPairList::setPyObject",
                        "PropertyLists::setPyObject(",
                        1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyFloat::setPathValue", "setValue(", 1},
    ReviewedDelegation {
        "PropertyStandard.cpp:PropertyFloatConstraint::setConstraints",
        "_ConstStruct =",
        1
    },
    ReviewedDelegation {"PropertyStandard.cpp:PropertyString::setValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyString::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyString::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyUUID::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyStringList::setValues", "setValues(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMap::setValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMap::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMap::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyBool::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyBool::setPathValue", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyBoolList::setPyObject", "setValues(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyColor::setPyObject", "setValue(", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMaterial::setValue", "setDiffuseColor(", 3},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMaterial::setPyObject", "setValue(", 1},
    ReviewedDelegation {
        "PropertyStandard.cpp:PropertyMaterialList::setMinimumSizeOne",
        "_lValueList.resize(1)",
        1
    },
    ReviewedDelegation {"PropertyStandard.cpp:PropertyMaterialList::setValue", "setValue(", 1},
    ReviewedDelegation {
        "PropertyUnits.cpp:PropertyQuantityConstraint::setConstraints",
        "_ConstStruct =",
        1
    },
    ReviewedDelegation {"PropertyUnits.cpp:PropertyQuantityConstraint::setPyObject", "setValue(", 1},
    ReviewedDelegation {
        "PropertyPythonObject.cpp:PropertyPythonObject::fromString",
        "applyParsedString(parsed)",
        1
    },
    ReviewedDelegation {
        "PropertyContainer.cpp:PropertyContainer::addDynamicProperty",
        "dynamicProps.addDynamicProperty(",
        1
    },
    ReviewedDelegation {
        "PropertyContainer.cpp:PropertyData::addProperty",
        "Prop->syncType(",
        1
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyLinkSubList::removeValue",
        "setValues(links, subs)",
        1
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyLink::resetLinkNoNotify",
        "_pcLink = nullptr",
        1
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLinkSubList::addValue",
        "addValue(obj, std::vector<std::string>(subs), reset)",
        1
    },
    // Only retire derived dependency edges and their attached, visible backlinks.
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLinkContainer::removePropDeps",
        "std::erase_if(_PropDeps, [name = getName(), obj, owner](auto const& kv) {"
        "auto const& [pair, hidden] = kv; DocumentObject* dep = pair.second;"
        "if (obj && dep != obj) { return false; }"
        "if (owner && !hidden && dep && dep->isAttachedToDocument()) {"
        "dep->_removeBackLinkProp(name, owner, pair.first.c_str()); } return true; });",
        1
    },
    ReviewedDelegation {
        "PropertyLinks.cpp:PropertyXLinkContainer::clearDeps",
        "_Deps.clear()",
        1
    },
    ReviewedDelegation {
        "PropertyStandard.cpp:PropertyMaterialList::resizeByOneIfNeeded",
        "_lValueList.resize(size + 1)",
        1
    },
};

// These routes remain mandatory even when another branch is directly bracketed.
constexpr std::array requiredListFallbacks {
    ReviewedDelegation {"PropertyStandard.cpp:PropertyIntPairList::setPyObject", "PropertyLists::setPyObject(value)", 1},
    ReviewedDelegation {"PropertyStandard.cpp:PropertyBoolList::setPyObject", "inherited::setPyObject(value)", 1},
};

// Header-defined wrappers and configuration-only methods are reviewed separately so that a new
// inline mutator cannot disappear into the much larger out-of-line inventory.
constexpr std::array reviewedHeaderDelegations {
    ReviewedDelegation {"Property.h:setSinglePrecision", "{}", 1},
    ReviewedDelegation {"Property.h:clearTouchList", "_touchList.clear()", 1},
    ReviewedDelegation {"Property.h:setPyValues", "throw Base::NotImplementedError", 1},
    ReviewedDelegation {"Property.h:setPyObject", "_setPyObject(obj)", 1},
    ReviewedDelegation {"Property.h:setOrderRelevant", "setStatus(", 1},
    ReviewedDelegation {"Property.h:setValue", "setValues(", 2},
    ReviewedDelegation {"Property.h:setPyObject", "setValue(", 1},
    ReviewedDelegation {"Property.h:removeIf", "setValues(", 1},
    ReviewedDelegation {
        "PropertyContainer.h:removeDynamicProperty",
        "dynamicProps.removeDynamicProperty(",
        1
    },
    ReviewedDelegation {
        "PropertyContainer.h:setPropertyPrefix",
        "_propertyPrefix = prefix",
        1
    },
    ReviewedDelegation {"PropertyExpressionEngine.h:setValue", "{}", 1},
    ReviewedDelegation {
        "PropertyExpressionEngine.h:setValidator",
        "validator = f",
        1
    },
    ReviewedDelegation {"PropertyLinks.h:setScope", "_pcScope = scope", 1},
    ReviewedDelegation {"PropertyLinks.h:setAllowPartial", "(void)enable", 1},
    ReviewedDelegation {"PropertyLinks.h:setFlag", "_Flags.set(", 1},
    ReviewedDelegation {"PropertyLinks.h:setPyObject", "_setPyObject(obj)", 1},
    ReviewedDelegation {"PropertyOverrides.h:set", "p.setValue(v)", 1},
    ReviewedDelegation {"PropertyOverrides.h:clear", "_guards.clear()", 1},
    ReviewedDelegation {"PropertyStandard.h:setEditorName", "_editorTypeName = name", 1},
    ReviewedDelegation {"PropertyStandard.h:setDeletable", "candelete = on", 2},
    ReviewedDelegation {"PropertyStandard.h:setValue", "{;}", 1},
    ReviewedDelegation {"PropertyStandard.h:setValues", "setValue(map)", 2},
    ReviewedDelegation {"PropertyStandard.h:set1Value", "setValue(key, value)", 1},
    ReviewedDelegation {
        "PropertyStandard.h:setValue",
        "PropertyListsT<Material>::setValue(",
        1
    },
    ReviewedDelegation {"PropertyUnits.h:setUnit", "_Unit = u", 1},
    ReviewedDelegation {"PropertyUnits.h:setValue", "PropertyFloat::setValue(", 1},
    ReviewedDelegation {"PropertyUnits.h:setFormat", "_Format = fmt", 1},
};

constexpr std::array expectedSourceMutators {
    ExpectedMutatorInventory {"Property.cpp", "collection", 2},
    ExpectedMutatorInventory {"Property.cpp", "setter", 5},
    ExpectedMutatorInventory {"Property.cpp", "purge", 1},
    ExpectedMutatorInventory {"Property.cpp", "touch", 1},
    ExpectedMutatorInventory {"PropertyContainer.cpp", "collection", 2},
    ExpectedMutatorInventory {"PropertyContainer.cpp", "setter", 1},
    ExpectedMutatorInventory {"PropertyContainerPyImp.cpp", "setter", 5},
    ExpectedMutatorInventory {"PropertyExpressionEngine.cpp", "setter", 3},
    ExpectedMutatorInventory {"PropertyFile.cpp", "setter", 5},
    ExpectedMutatorInventory {"PropertyGeo.cpp", "setter", 14},
    ExpectedMutatorInventory {"PropertyLinks.cpp", "collection", 13},
    ExpectedMutatorInventory {"PropertyLinks.cpp", "setter", 48},
    ExpectedMutatorInventory {"PropertyPythonObject.cpp", "conversion", 1},
    ExpectedMutatorInventory {"PropertyPythonObject.cpp", "setter", 2},
    ExpectedMutatorInventory {"PropertyStandard.cpp", "collection", 2},
    ExpectedMutatorInventory {"PropertyStandard.cpp", "setter", 105},
    ExpectedMutatorInventory {"PropertyUnits.cpp", "setter", 4},
};

constexpr std::array expectedHeaderMutators {
    ExpectedMutatorInventory {"Property.h", "collection", 2},
    ExpectedMutatorInventory {"Property.h", "setter", 12},
    ExpectedMutatorInventory {"PropertyContainer.h", "collection", 1},
    ExpectedMutatorInventory {"PropertyContainer.h", "setter", 1},
    ExpectedMutatorInventory {"PropertyExpressionEngine.h", "setter", 2},
    ExpectedMutatorInventory {"PropertyLinks.h", "setter", 4},
    ExpectedMutatorInventory {"PropertyOverrides.h", "collection", 1},
    ExpectedMutatorInventory {"PropertyOverrides.h", "setter", 1},
    ExpectedMutatorInventory {"PropertyStandard.h", "collection", 1},
    ExpectedMutatorInventory {"PropertyStandard.h", "setter", 8},
    ExpectedMutatorInventory {"PropertyUnits.h", "setter", 3},
};

// Restore/RestoreDocFile execute under the document restore publication boundary, while Paste is
// reached by the transaction undo/redo boundary. Keep their complete definition inventory exact so
// a new lifecycle-named storage writer cannot bypass an explicit collaboration review merely
// because it does not use a conventional set/add/remove prefix.
constexpr std::array expectedLifecycleMutators {
    ExpectedMutatorInventory {"Property.cpp", "Paste", 1},
    ExpectedMutatorInventory {"PropertyContainer.cpp", "Restore", 1},
    ExpectedMutatorInventory {"PropertyExpressionEngine.cpp", "Paste", 1},
    ExpectedMutatorInventory {"PropertyExpressionEngine.cpp", "Restore", 1},
    ExpectedMutatorInventory {"PropertyFile.cpp", "Paste", 1},
    ExpectedMutatorInventory {"PropertyFile.cpp", "Restore", 1},
    ExpectedMutatorInventory {"PropertyFile.cpp", "RestoreDocFile", 1},
    ExpectedMutatorInventory {"PropertyGeo.cpp", "Paste", 7},
    ExpectedMutatorInventory {"PropertyGeo.cpp", "Restore", 6},
    ExpectedMutatorInventory {"PropertyGeo.cpp", "RestoreDocFile", 2},
    ExpectedMutatorInventory {"PropertyLinks.cpp", "Paste", 6},
    ExpectedMutatorInventory {"PropertyLinks.cpp", "Restore", 7},
    ExpectedMutatorInventory {"PropertyPythonObject.cpp", "Paste", 1},
    ExpectedMutatorInventory {"PropertyPythonObject.cpp", "Restore", 1},
    ExpectedMutatorInventory {"PropertyPythonObject.cpp", "RestoreDocFile", 1},
    ExpectedMutatorInventory {"PropertyStandard.cpp", "Paste", 19},
    ExpectedMutatorInventory {"PropertyStandard.cpp", "Restore", 21},
    ExpectedMutatorInventory {"PropertyStandard.cpp", "RestoreDocFile", 3},
};

std::filesystem::path locateRepository()
{
    std::vector<std::filesystem::path> candidates {
        std::filesystem::absolute(std::filesystem::path(__FILE__)).parent_path(),
        std::filesystem::current_path(),
    };
#ifdef DATADIR
    candidates.emplace_back(std::filesystem::path(DATADIR).parent_path());
#endif
    for (auto cursor : candidates) {
        while (!cursor.empty()) {
            if (std::filesystem::exists(cursor / "src/App/Property.cpp")
                && std::filesystem::exists(cursor / "src/App/PropertyLinks.cpp")
                && std::filesystem::exists(cursor / "src/App/PropertyStandard.cpp")) {
                return cursor;
            }
            const auto parent = cursor.parent_path();
            if (parent == cursor) {
                break;
            }
            cursor = parent;
        }
    }
    return {};
}

std::string readTextFile(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream contents;
    contents << stream.rdbuf();
    return contents.str();
}

std::string sha256File(const std::filesystem::path& path)
{
    return QCryptographicHash::hash(QByteArray::fromStdString(readTextFile(path)),
                                    QCryptographicHash::Sha256)
        .toHex()
        .toStdString();
}

struct ScopedBoolPreference
{
    ScopedBoolPreference(ParameterGrp::handle group,
                         std::string name,
                         const bool value)
        : group(std::move(group))
        , name(std::move(name))
    {
        for (const auto& [key, existing] : this->group->GetBoolMap()) {
            if (key == this->name) {
                wasPresent = true;
                previous = existing;
                break;
            }
        }
        this->group->SetBool(this->name.c_str(), value);
    }

    ~ScopedBoolPreference()
    {
        if (wasPresent) {
            group->SetBool(name.c_str(), previous);
        }
        else {
            group->RemoveBool(name.c_str());
        }
    }

    ParameterGrp::handle group;
    std::string name;
    bool wasPresent {false};
    bool previous {false};
};

struct ScopedIntPreference
{
    ScopedIntPreference(ParameterGrp::handle group,
                        std::string name,
                        const long value)
        : group(std::move(group))
        , name(std::move(name))
    {
        for (const auto& [key, existing] : this->group->GetIntMap()) {
            if (key == this->name) {
                wasPresent = true;
                previous = existing;
                break;
            }
        }
        this->group->SetInt(this->name.c_str(), value);
    }

    ~ScopedIntPreference()
    {
        if (wasPresent) {
            group->SetInt(name.c_str(), previous);
        }
        else {
            group->RemoveInt(name.c_str());
        }
    }

    ParameterGrp::handle group;
    std::string name;
    bool wasPresent {false};
    long previous {0};
};

struct ScopedAsciiPreference
{
    ScopedAsciiPreference(ParameterGrp::handle group,
                          std::string name,
                          std::string value)
        : group(std::move(group))
        , name(std::move(name))
    {
        for (const auto& [key, existing] : this->group->GetASCIIMap()) {
            if (key == this->name) {
                wasPresent = true;
                previous = existing;
                break;
            }
        }
        this->group->SetASCII(this->name.c_str(), value);
    }

    ~ScopedAsciiPreference()
    {
        if (wasPresent) {
            group->SetASCII(name.c_str(), previous);
        }
        else {
            group->RemoveASCII(name.c_str());
        }
    }

    ParameterGrp::handle group;
    std::string name;
    bool wasPresent {false};
    std::string previous;
};

// Preserve byte offsets while removing everything that could make a comment or literal look like
// a guard, notification, delegation, or even a function definition to the source audit.
std::string lexicallySanitized(std::string source)
{
    enum class LexicalState
    {
        Code,
        LineComment,
        BlockComment,
        String,
        Character
    };
    LexicalState state = LexicalState::Code;
    bool escaped = false;
    for (std::size_t index = 0; index < source.size(); ++index) {
        const char current = source[index];
        const char next = index + 1 < source.size() ? source[index + 1] : '\0';
        if (state == LexicalState::Code) {
            if (current == '/' && next == '/') {
                source[index] = source[index + 1] = ' ';
                state = LexicalState::LineComment;
                ++index;
            }
            else if (current == '/' && next == '*') {
                source[index] = source[index + 1] = ' ';
                state = LexicalState::BlockComment;
                ++index;
            }
            else if (current == '"') {
                source[index] = ' ';
                state = LexicalState::String;
                escaped = false;
            }
            else if (current == '\'') {
                source[index] = ' ';
                state = LexicalState::Character;
                escaped = false;
            }
        }
        else if (state == LexicalState::LineComment) {
            if (current == '\n') {
                state = LexicalState::Code;
            }
            else {
                source[index] = ' ';
            }
        }
        else if (state == LexicalState::BlockComment) {
            if (current == '*' && next == '/') {
                source[index] = source[index + 1] = ' ';
                state = LexicalState::Code;
                ++index;
            }
            else if (current != '\n') {
                source[index] = ' ';
            }
        }
        else {
            const char terminator = state == LexicalState::String ? '"' : '\'';
            if (current != '\n') {
                source[index] = ' ';
            }
            if (escaped) {
                escaped = false;
            }
            else if (current == '\\') {
                escaped = true;
            }
            else if (current == terminator) {
                state = LexicalState::Code;
            }
        }
    }
    return source;
}

std::size_t matchingBrace(const std::string& source, std::size_t opening)
{
    enum class LexicalState
    {
        Code,
        LineComment,
        BlockComment,
        String,
        Character
    };
    LexicalState state = LexicalState::Code;
    bool escaped = false;
    int depth = 0;
    for (std::size_t index = opening; index < source.size(); ++index) {
        const char current = source[index];
        const char next = index + 1 < source.size() ? source[index + 1] : '\0';
        if (state == LexicalState::Code) {
            if (current == '/' && next == '/') {
                state = LexicalState::LineComment;
                ++index;
            }
            else if (current == '/' && next == '*') {
                state = LexicalState::BlockComment;
                ++index;
            }
            else if (current == '"') {
                state = LexicalState::String;
                escaped = false;
            }
            else if (current == '\'') {
                state = LexicalState::Character;
                escaped = false;
            }
            else if (current == '{') {
                ++depth;
            }
            else if (current == '}' && --depth == 0) {
                return index;
            }
        }
        else if (state == LexicalState::LineComment) {
            if (current == '\n') {
                state = LexicalState::Code;
            }
        }
        else if (state == LexicalState::BlockComment) {
            if (current == '*' && next == '/') {
                state = LexicalState::Code;
                ++index;
            }
        }
        else {
            const char terminator = state == LexicalState::String ? '"' : '\'';
            if (escaped) {
                escaped = false;
            }
            else if (current == '\\') {
                escaped = true;
            }
            else if (current == terminator) {
                state = LexicalState::Code;
            }
        }
    }
    return std::string::npos;
}

std::string compacted(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    std::ranges::copy_if(text, std::back_inserter(result), [](unsigned char character) {
        return !std::isspace(character);
    });
    return result;
}

bool containsEvidence(std::string_view sanitizedBody, std::string_view evidence)
{
    return compacted(sanitizedBody).find(compacted(evidence)) != std::string::npos;
}

// These mixed-path setters must retain both their delegation and their safeguards.
// Match ordered, specific code fragments on sanitized source, not comments or strings.
bool orderedEvidence(std::string_view body, std::initializer_list<std::string_view> fragments)
{
    const auto text = compacted(body);
    std::size_t next = 0;
    for (auto fragment : fragments) {
        const auto needle = compacted(fragment);
        const auto found = text.find(needle, next);
        if (found == std::string::npos) {
            return false;
        }
        next = found + needle.size();
    }
    return true;
}

// Deliberately narrow shapes for these two mixed routes, not a C++ parser.
// Equality on the list body prevents a nested or early-return path from satisfying
// a check meant for the unconditional path. Update this guard when the route changes.
bool listPythonRoutes(std::string_view body)
{
    return compacted(body) == compacted(R"(
        { if (indices.empty()) {
            ListT values {}; values.reserve(vals.size());
            for (auto* valsContent : vals) { values.push_back(getPyValue(valsContent)); }
            setValues(std::move(values)); return;
          }
          assert(vals.size() == indices.size());
          std::vector<T> values; values.reserve(vals.size());
          for (auto* value : vals) { values.push_back(getPyValue(value)); }
          atomic_change guard(*this);
          for (std::size_t i = 0; i < indices.size(); ++i) {
              set1Value(indices[i], values[i]);
          }
          guard.tryInvoke(); }
    )");
}

bool linkPythonRoutes(std::string_view body)
{
    const auto text = compacted(body);
    const std::string prefix = compacted(R"(
        { const auto& type = typeid(*this);
          if (!indices.empty() && (type == typeid(PropertyLinkList)
              || type == typeid(PropertyLinkListGlobal) || type == typeid(PropertyLinkListChild)
              || type == typeid(PropertyLinkListHidden))) {
    )");
    if (text.find(prefix) != 0) {
        return false;
    }
    const auto opening = prefix.size() - 1;
    const auto closing = matchingBrace(text, opening);
    if (closing == std::string::npos
        || text.substr(closing + 1) != "inherited::setPyValues(values,indices);}") {
        return false;
    }
    const auto preflight = text.substr(opening, closing - opening + 1);
    // Reject the known whole-preflight dead branch; runtime tests cover behavior.
    // This narrow check does not prove arbitrary control-flow reachability.
    if (preflight.starts_with("{if(false){")) {
        return false;
    }
    // The branch validates a staged copy; it must not return or write the property.
    if (preflight.find("return") != std::string::npos
        || preflight.find("_lValueList") != preflight.rfind("_lValueList")
        || preflight.find("set1Value(") != std::string::npos
        || preflight.find("setValues(") != std::string::npos) {
        return false;
    }
    return orderedEvidence(preflight, {
        "converted.push_back(getPyValue(value))", "auto staged = _lValueList",
        "if (index < staged.size() && staged[index] == value)", "continue;",
        "if (!value || !value->isAttachedToDocument())", "throw Base::ValueError",
        "if (index == staged.size())", "staged.push_back(value)", "staged[index] = value"
    });
}

std::size_t probableMutation(std::string_view body, std::size_t begin, std::size_t end)
{
    static const std::regex mutation(
        R"((?:^|[^=!<>])=(?!=)|\.(?:assign|clear|insert|erase|emplace(?:_back)?|push_back|pop_back|resize|swap|[sS]et(?:[A-Z0-9_]\w*)?|reset)\s*\()"
    );
    if (begin >= end || end > body.size()) {
        return std::string_view::npos;
    }
    const std::string range(body.substr(begin, end - begin));
    std::smatch match;
    if (!std::regex_search(range, match, mutation)) {
        return std::string_view::npos;
    }
    return begin + static_cast<std::size_t>(match.position());
}

std::size_t ownedMutation(std::string_view body, std::size_t begin, std::size_t end)
{
    static const std::regex mutation(
        R"(\b_[A-Za-z]\w*(?:\s*\[[^\]]*\])?\s*(?:=(?!=)|\.(?:assign|clear|insert|erase|emplace(?:_back)?|push_back|pop_back|resize|swap|[sS]et(?:[A-Z0-9_]\w*)?|reset)\s*\()|(?:->|\.)_(?:add|remove|delete|clear|insert|erase|set|reset)[A-Z0-9_]\w*\s*\()"
    );
    if (begin >= end || end > body.size()) {
        return std::string_view::npos;
    }
    const std::string range(body.substr(begin, end - begin));
    std::smatch match;
    if (!std::regex_search(range, match, mutation)) {
        return std::string_view::npos;
    }
    return begin + static_cast<std::size_t>(match.position());
}

bool directlyBracketedOrRejected(std::string_view sanitizedBody)
{
    const auto about = sanitizedBody.find("aboutToSetValue");
    const auto notified = sanitizedBody.rfind("hasSetValue");
    if (about != std::string_view::npos && notified != std::string_view::npos
        && about < notified
        && ownedMutation(sanitizedBody, 0, about) == std::string_view::npos
        && probableMutation(sanitizedBody, about, notified) != std::string_view::npos
        && ownedMutation(sanitizedBody, notified, sanitizedBody.size())
            == std::string_view::npos) {
        return true;
    }

    auto atomic = sanitizedBody.find("AtomicPropertyChange");
    const auto typedAtomic = sanitizedBody.find("atomic_change");
    if (atomic == std::string_view::npos
        || (typedAtomic != std::string_view::npos && typedAtomic < atomic)) {
        atomic = typedAtomic;
    }
    const auto invoked = sanitizedBody.rfind("tryInvoke");
    if (atomic != std::string_view::npos && invoked != std::string_view::npos
        && atomic < invoked
        && ownedMutation(sanitizedBody, 0, atomic) == std::string_view::npos
        && probableMutation(sanitizedBody, atomic, invoked) != std::string_view::npos
        && ownedMutation(sanitizedBody, invoked, sanitizedBody.size())
            == std::string_view::npos) {
        return true;
    }

    const auto enforced = sanitizedBody.find("enforceAtomicPresentationMutationTarget");
    const auto published = sanitizedBody.rfind("publishPropertyMutation");
    if (enforced != std::string_view::npos) {
        const auto mutation = probableMutation(sanitizedBody, enforced, sanitizedBody.size());
        return mutation == std::string_view::npos
            || (published != std::string_view::npos && enforced < mutation && mutation < published
                && ownedMutation(sanitizedBody, 0, enforced) == std::string_view::npos
                && ownedMutation(sanitizedBody, published, sanitizedBody.size())
                    == std::string_view::npos);
    }
    return published != std::string_view::npos
        && probableMutation(sanitizedBody, 0, published) != std::string_view::npos
        && ownedMutation(sanitizedBody, published, sanitizedBody.size())
            == std::string_view::npos;
}

std::string_view mutatorCategory(std::string_view name)
{
    if (name == "fromString") {
        return "conversion";
    }
    if (name == "touch") {
        return "touch";
    }
    if (name.starts_with("purge")) {
        return "purge";
    }
    if (name.starts_with("set")) {
        return "setter";
    }
    return "collection";
}

struct ScopedTemporaryDirectory
{
    explicit ScopedTemporaryDirectory(std::string_view prefix)
        : path(std::filesystem::temp_directory_path()
               / (std::string(prefix)
                  + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        std::filesystem::create_directories(path);
    }

    ~ScopedTemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

struct ScopedApplicationDocument
{
    explicit ScopedApplicationDocument(std::string_view prefix)
        : name(App::GetApplication().getUniqueDocumentName(std::string(prefix).c_str()))
        , document(App::GetApplication().newDocument(name.c_str(), "collaborationBoundaryUser"))
    {}

    ~ScopedApplicationDocument()
    {
        if (document && App::GetApplication().getDocument(name.c_str())) {
            App::GetApplication().closeDocument(name.c_str());
        }
    }

    std::string name;
    App::Document* document;
};

std::optional<std::string> pythonActiveDocumentName()
{
    Base::PyGILStateLocker lock;
    Py::Object active = Py::Module("FreeCAD").getAttr("ActiveDocument");
    if (active.isNone()) {
        return std::nullopt;
    }
    return Py::String(active.getAttr("Name")).as_std_string();
}

struct PythonLookupResult
{
    bool ok {false};
    bool isNone {false};
    std::string value;
    std::vector<std::string> keys;
    std::vector<std::string> values;
    std::string errorType;
};

std::string pythonString(PyObject* object)
{
    if (!object) {
        return {};
    }
    PyObject* text = PyObject_Str(object);
    if (!text) {
        PyErr_Clear();
        return {};
    }
    const char* utf8 = PyUnicode_AsUTF8(text);
    std::string result = utf8 ? utf8 : std::string();
    if (!utf8) {
        PyErr_Clear();
    }
    Py_DECREF(text);
    return result;
}

void capturePythonException(PythonLookupResult& result)
{
    PyObject* type = nullptr;
    PyObject* value = nullptr;
    PyObject* traceback = nullptr;
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);
    if (type) {
        PyObject* name = PyObject_GetAttrString(type, "__name__");
        if (name) {
            result.errorType = pythonString(name);
            Py_DECREF(name);
        }
        else {
            PyErr_Clear();
        }
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
    PyErr_Clear();
}

PythonLookupResult callPythonLookup(const char* functionName, const std::string* argument = nullptr)
{
    PythonLookupResult result;
    Base::PyGILStateLocker lock;
    PyObject* module = PyImport_ImportModule("FreeCAD");
    PyObject* function = module ? PyObject_GetAttrString(module, functionName) : nullptr;
    Py_XDECREF(module);
    if (!function) {
        capturePythonException(result);
        return result;
    }
    PyObject* callArgument =
        argument ? PyUnicode_FromStringAndSize(argument->data(), argument->size()) : nullptr;
    PyObject* value = argument ? PyObject_CallOneArg(function, callArgument)
                               : PyObject_CallNoArgs(function);
    Py_XDECREF(callArgument);
    Py_DECREF(function);
    if (!value) {
        capturePythonException(result);
        return result;
    }
    result.ok = true;
    if (value == Py_None) {
        result.isNone = true;
    }
    else {
        PyObject* name = PyObject_GetAttrString(value, "Name");
        if (name) {
            result.value = pythonString(name);
            Py_DECREF(name);
        }
        else {
            PyErr_Clear();
            result.ok = false;
        }
    }
    Py_DECREF(value);
    return result;
}

PythonLookupResult pythonActiveDocumentLookup()
{
    return callPythonLookup("activeDocument");
}

PythonLookupResult pythonNamedLookup(const char* function, std::string_view name)
{
    const std::string owned(name);
    return callPythonLookup(function, &owned);
}

PythonLookupResult pythonListDocumentsLookup(bool sort)
{
    PythonLookupResult result;
    Base::PyGILStateLocker lock;
    PyObject* module = PyImport_ImportModule("FreeCAD");
    PyObject* function = module ? PyObject_GetAttrString(module, "listDocuments") : nullptr;
    Py_XDECREF(module);
    if (!function) {
        capturePythonException(result);
        return result;
    }
    PyObject* argument = PyBool_FromLong(sort ? 1 : 0);
    PyObject* value = PyObject_CallOneArg(function, argument);
    Py_DECREF(argument);
    Py_DECREF(function);
    if (!value) {
        capturePythonException(result);
        return result;
    }
    result.ok = true;
    Py_ssize_t position = 0;
    PyObject* key = nullptr;
    PyObject* item = nullptr;
    while (PyDict_Next(value, &position, &key, &item)) {
        result.keys.emplace_back(PyUnicode_AsUTF8(key));
        PyObject* name = PyObject_GetAttrString(item, "Name");
        result.values.push_back(name ? pythonString(name) : std::string());
        Py_XDECREF(name);
        if (!name) {
            PyErr_Clear();
        }
    }
    Py_DECREF(value);
    EXPECT_EQ(result.keys, result.values);
    return result;
}

class AdmissionHook
{
public:
    explicit AdmissionHook(std::function<void()> action, bool repeat = false)
        : _action(std::move(action))
        , _repeat(repeat)
    {
        Active = this;
        App::Internal::setPostLifecycleAdmissionHookForTesting(&invoke);
    }

    ~AdmissionHook()
    {
        App::Internal::setPostLifecycleAdmissionHookForTesting(nullptr);
        if (Active == this) {
            Active = nullptr;
        }
    }

private:
    static void invoke()
    {
        auto* self = Active;
        if (!self || !self->_action) {
            return;
        }
        if (self->_repeat) {
            self->_action();
            return;
        }
        auto action = std::move(self->_action);
        self->_action = {};
        action();
    }

    inline static AdmissionHook* Active {nullptr};
    std::function<void()> _action;
    bool _repeat {false};
};

class ManualOwnerDispatcher
{
    struct Task
    {
        std::function<void()> fn;
        std::promise<void> done;
    };

public:
    ManualOwnerDispatcher()
    {
        sActive.store(this, std::memory_order_release);
    }

    ~ManualOwnerDispatcher()
    {
        sActive.store(nullptr, std::memory_order_release);
        runAll();
    }

    static bool isMain()
    {
        const auto* active = sActive.load(std::memory_order_acquire);
        return !active || active->_owner == std::this_thread::get_id();
    }

    static void invoke(std::function<void()>&& fn, bool blocking)
    {
        auto* active = sActive.load(std::memory_order_acquire);
        if (!active || active->_owner == std::this_thread::get_id()) {
            fn();
            return;
        }
        auto task = std::make_shared<Task>();
        task->fn = std::move(fn);
        {
            std::lock_guard lock(active->_mutex);
            active->_tasks.push_back(task);
        }
        active->_changed.notify_all();
        if (blocking) {
            task->done.get_future().wait();
        }
    }

    bool waitForPending()
    {
        std::unique_lock lock(_mutex);
        return _changed.wait_for(lock, tests::scaledTimeout(std::chrono::seconds(5)),
                                 [&] { return !_tasks.empty(); });
    }

    bool runOne()
    {
        std::shared_ptr<Task> task;
        {
            std::lock_guard lock(_mutex);
            if (_tasks.empty()) {
                return false;
            }
            task = std::move(_tasks.front());
            _tasks.pop_front();
        }
        try {
            task->fn();
            task->done.set_value();
        }
        catch (...) {
            task->done.set_exception(std::current_exception());
        }
        return true;
    }

    void runAll()
    {
        while (runOne()) {}
    }

private:
    inline static std::atomic<ManualOwnerDispatcher*> sActive {nullptr};
    const std::thread::id _owner {std::this_thread::get_id()};
    std::mutex _mutex;
    std::condition_variable _changed;
    std::deque<std::shared_ptr<Task>> _tasks;
};

class DocumentCollaborationBoundaryTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _documentName = App::GetApplication().getUniqueDocumentName("collaborationBoundary");
        _document = App::GetApplication().newDocument(
            _documentName.c_str(),
            "collaborationBoundaryUser"
        );
        _document->setMaxUndoStackSize(20);
    }

    void TearDown() override
    {
        App::Internal::setBackupPolicyBeforeInstallHookForTesting({});
        App::Internal::setBackupPolicyCheckpointHookForTesting({});
        App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);
        if (_document) {
            if (App::GetApplication().getDocument(_documentName.c_str())) {
                App::GetApplication().closeDocument(_documentName.c_str());
            }
            _document = nullptr;
        }
    }

    App::Document* document() const
    {
        return _document;
    }

    App::DocumentRevisionIndex& revisions() const
    {
        return _document->collaborationRevisions();
    }

    DocumentRevision wildcardRevision() const
    {
        return revisions().current(wildcardKey());
    }

    std::vector<App::DocumentRevisionKey> dependencyKeysFor(std::string_view objectName) const
    {
        return {
            DocumentRevisionKey::objectExistence(std::string(objectName)),
            DocumentRevisionKey::objectModel(std::string(objectName)),
            DocumentRevisionKey::objectStructure(std::string(objectName)),
            DocumentRevisionKey::documentStructure(),
            DocumentRevisionKey::unknownModelMutation(),
        };
    }

    std::vector<App::DocumentRevisionKey> dependencyKeysFor(const App::DocumentObject& object) const
    {
        return dependencyKeysFor(object.getNameInDocument());
    }

    std::vector<App::DocumentRevisionObservation> captureFor(std::string_view objectName) const
    {
        return revisions().capture(dependencyKeysFor(objectName));
    }

    void expectExactDeltasAndConflicts(
        const std::vector<App::DocumentRevisionObservation>& before,
        const std::array<DocumentRevision, 5>& deltas,
        std::string_view ingress
    ) const
    {
        ASSERT_EQ(before.size(), deltas.size()) << ingress;
        const auto after = revisions().capture(dependencyKeysFor(before.front().key.subject));
        ASSERT_EQ(after.size(), before.size()) << ingress;

        std::size_t expectedConflictCount = 0;
        for (std::size_t index = 0; index < before.size(); ++index) {
            EXPECT_EQ(after[index].key, before[index].key) << ingress;
            EXPECT_EQ(after[index].revision, before[index].revision + deltas[index])
                << ingress << " key index " << index;
            expectedConflictCount += deltas[index] != 0 ? 1U : 0U;
        }

        const auto conflicts = revisions().validate(before);
        ASSERT_EQ(conflicts.size(), expectedConflictCount) << ingress;
        std::size_t conflictIndex = 0;
        for (std::size_t index = 0; index < before.size(); ++index) {
            if (deltas[index] == 0) {
                continue;
            }
            EXPECT_EQ(conflicts[conflictIndex].key, before[index].key) << ingress;
            EXPECT_EQ(conflicts[conflictIndex].expected, before[index].revision) << ingress;
            EXPECT_EQ(conflicts[conflictIndex].current, after[index].revision) << ingress;
            ++conflictIndex;
        }
    }

private:
    std::string _documentName;
    App::Document* _document {};
};

}  // namespace

TEST_F(DocumentCollaborationBoundaryTest, emptyNewDocumentHasNoPendingFileChanges)
{
    EXPECT_STREQ(document()->Label.getValue(), "collaborationBoundaryUser");
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::NotSaved);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getPendingFileChanges().toUnderlyingType(), 0);
}

TEST_F(DocumentCollaborationBoundaryTest,
       applicationTransactionCloseAndPublicHistoryPreserveNativeSemantics)
{
    auto* target = document()->addObject<App::FeatureTest>("HistoryTarget");
    ASSERT_NE(target, nullptr);
    target->Label.setValue("Before");
    document()->clearUndos();
    App::GetApplication().setActiveDocument(document());

    const auto commitId = App::GetApplication().setActiveTransaction(
        App::TransactionName {.name = "coordinator application commit", .temporary = false});
    ASSERT_NE(commitId, App::NullTransaction);
    target->Label.setValue("Committed");
    ASSERT_TRUE(document()->hasPendingTransaction());
    EXPECT_TRUE(App::GetApplication().commitTransaction(commitId));
    EXPECT_FALSE(document()->hasPendingTransaction());
    EXPECT_EQ(document()->getAvailableUndos(), 1);
    EXPECT_STREQ(target->Label.getValue(), "Committed");

    ASSERT_TRUE(document()->undo());
    EXPECT_STREQ(target->Label.getValue(), "Before");
    ASSERT_TRUE(document()->redo());
    EXPECT_STREQ(target->Label.getValue(), "Committed");
    document()->clearUndos();

    const auto abortId = App::GetApplication().setActiveTransaction(
        App::TransactionName {.name = "coordinator application abort", .temporary = false});
    ASSERT_NE(abortId, App::NullTransaction);
    target->Label.setValue("Aborted");
    ASSERT_TRUE(document()->hasPendingTransaction());
    EXPECT_TRUE(App::GetApplication().abortTransaction(abortId));
    EXPECT_FALSE(document()->hasPendingTransaction());
    EXPECT_EQ(document()->getAvailableUndos(), 0);
    EXPECT_STREQ(target->Label.getValue(), "Committed");
}

TEST_F(DocumentCollaborationBoundaryTest,
       applicationTransactionRejectsUntypedCrossDocumentCommitBeforeClosingEitherDocument)
{
    ScopedApplicationDocument otherDocument("collaborationBoundaryOther");
    ASSERT_NE(otherDocument.document, nullptr);
    otherDocument.document->setMaxUndoStackSize(20);

    auto* first = document()->addObject<App::FeatureTest>("FirstTarget");
    auto* second = otherDocument.document->addObject<App::FeatureTest>("SecondTarget");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    first->Label.setValue("Before first");
    second->Label.setValue("Before second");
    document()->clearUndos();
    otherDocument.document->clearUndos();

    auto& application = App::GetApplication();
    const auto transactionId = application.openGlobalTransaction(
        App::TransactionName {.name = "unsupported cross-document commit", .temporary = false});
    ASSERT_NE(transactionId, App::NullTransaction);
    first->Label.setValue("Pending first");
    second->Label.setValue("Pending second");
    ASSERT_TRUE(document()->hasPendingTransaction());
    ASSERT_TRUE(otherDocument.document->hasPendingTransaction());
    ASSERT_EQ(document()->getBookedTransactionID(), transactionId);
    ASSERT_EQ(otherDocument.document->getBookedTransactionID(), transactionId);
    ASSERT_EQ(document()->getAvailableUndos(), 1);
    ASSERT_EQ(otherDocument.document->getAvailableUndos(), 1);

    EXPECT_FALSE(application.commitTransaction(transactionId));
    EXPECT_TRUE(application.transactionIsActive(transactionId));
    EXPECT_TRUE(document()->hasPendingTransaction());
    EXPECT_TRUE(otherDocument.document->hasPendingTransaction());
    EXPECT_EQ(document()->getAvailableUndos(), 1);
    EXPECT_EQ(otherDocument.document->getAvailableUndos(), 1);
    EXPECT_STREQ(first->Label.getValue(), "Pending first");
    EXPECT_STREQ(second->Label.getValue(), "Pending second");

    ASSERT_TRUE(application.abortTransaction(transactionId));
    EXPECT_FALSE(application.transactionIsActive(transactionId));
    EXPECT_FALSE(document()->hasPendingTransaction());
    EXPECT_FALSE(otherDocument.document->hasPendingTransaction());
    EXPECT_EQ(document()->getAvailableUndos(), 0);
    EXPECT_EQ(otherDocument.document->getAvailableUndos(), 0);
    EXPECT_STREQ(first->Label.getValue(), "Before first");
    EXPECT_STREQ(second->Label.getValue(), "Before second");
}

TEST_F(DocumentCollaborationBoundaryTest, activeTransactionRefusesUnavailableSelection)
{
    auto& application = App::GetApplication();
    application.setActiveDocument(document());
    auto gate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    ASSERT_TRUE(gate);
    const auto bookedId = application.setActiveTransaction(
        App::TransactionName {.name = "real booked transaction", .temporary = false});
    ASSERT_NE(bookedId, App::NullTransaction);
    const auto globalId = application.openGlobalTransaction(
        App::TransactionName {.name = "active transaction sentinel", .temporary = false});
    ASSERT_NE(globalId, App::NullTransaction);
    const auto setSealed = [&](bool sealed) {
        std::lock_guard lock(gate->mutex);
        gate->sealed = sealed;
        gate->changed.notify_all();
    };
    const auto cleanup = qScopeGuard([&] {
        setSealed(false);
        if (const int booked = document()->getBookedTransactionID()) {
            static_cast<void>(application.abortTransaction(booked));
        }
        if (application.transactionIsActive(globalId)) {
            static_cast<void>(application.abortTransaction(globalId));
        }
        application.setActiveDocument(static_cast<App::Document*>(nullptr));
    });
    setSealed(true);
    EXPECT_EQ(
        application.setActiveTransaction(
            App::TransactionName {.name = "sealed selection", .temporary = false}),
        App::NullTransaction);
    EXPECT_EQ(document()->getBookedTransactionID(), bookedId);
    EXPECT_TRUE(application.transactionIsActive(bookedId));
    EXPECT_FALSE(application.closeActiveTransaction(App::TransactionCloseMode::Commit));
    EXPECT_EQ(document()->getBookedTransactionID(), bookedId);
    EXPECT_TRUE(application.transactionIsActive(bookedId));
    EXPECT_EQ(application.getGlobalTransaction(), globalId);
    EXPECT_TRUE(application.transactionIsActive(globalId));
    setSealed(false);
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return false; }, [](std::function<void()>&& fn, bool) { fn(); });
        EXPECT_THROW(
            static_cast<void>(application.setActiveTransaction(
                App::TransactionName {.name = "foreign selection", .temporary = false})),
            App::DocumentWouldBlock);
        EXPECT_THROW(
            static_cast<void>(application.closeActiveTransaction(App::TransactionCloseMode::Abort)),
            App::DocumentWouldBlock);
    }
    EXPECT_EQ(document()->getBookedTransactionID(), bookedId);
    EXPECT_TRUE(application.transactionIsActive(bookedId));
    EXPECT_TRUE(application.abortTransaction(globalId));
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    const auto fallbackId = application.setActiveTransaction(
        App::TransactionName {.name = "no active global fallback", .temporary = false});
    ASSERT_NE(fallbackId, App::NullTransaction);
    EXPECT_EQ(application.getGlobalTransaction(), fallbackId);
    EXPECT_TRUE(application.closeActiveTransaction(App::TransactionCloseMode::Abort));
    EXPECT_EQ(application.getGlobalTransaction(), App::NullTransaction);
    std::lock_guard gateLock(gate->mutex);
    EXPECT_EQ(gate->activeAccesses, 0u);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionObserverCanCloseUnrelatedDocument)
{
    ScopedApplicationDocument otherDocument("transactionObserverOther");
    ASSERT_NE(otherDocument.document, nullptr);
    auto* target = document()->addObject<App::FeatureTest>("TransactionTarget");
    ASSERT_NE(target, nullptr);

    auto& application = App::GetApplication();
    const auto id = application.openGlobalTransaction(
        App::TransactionName {.name = "temporary", .temporary = true}
    );
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");
    ASSERT_EQ(document()->getBookedTransactionID(), id);
    ASSERT_NE(otherDocument.document->getBookedTransactionID(), id);
    application.setTransactionName(id, App::TransactionName {.name = "renamed", .temporary = false});

    bool observerCalled = false;
    bool closeSucceeded = false;
    const fastsignals::scoped_connection observer = document()->signalCommitTransaction.connect(
        [&](const App::Document&) {
            observerCalled = true;
            closeSucceeded = application.closeDocument(otherDocument.name.c_str());
        }
    );
    ASSERT_TRUE(application.commitTransaction(id));
    EXPECT_TRUE(observerCalled);
    ASSERT_TRUE(closeSucceeded);
    otherDocument.document = nullptr;
    EXPECT_EQ(application.getDocument(otherDocument.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionDescriptionRenamesPendingDocumentHistory)
{
    auto* target = document()->addObject<App::FeatureTest>("DescriptionTarget");
    ASSERT_NE(target, nullptr);
    document()->clearUndos();
    auto& application = App::GetApplication();
    const auto id = application.openGlobalTransaction(
        App::TransactionName {.name = "temporary description", .temporary = true}
    );
    ASSERT_NE(id, App::NullTransaction);
    target->Label.setValue("changed");
    ASSERT_EQ(document()->getBookedTransactionID(), id);
    ASSERT_TRUE(application.transactionTmpName(id));

    application.setTransactionDescription(
        id,
        App::TransactionDescription {
            .initiator = document(),
            .name = {.name = "final description", .temporary = false}
        }
    );
    EXPECT_EQ(application.getTransactionName(id), "final description");
    EXPECT_FALSE(application.transactionTmpName(id));
    ASSERT_TRUE(application.commitTransaction(id));
    EXPECT_EQ(document()->getAvailableUndoNames(), std::vector<std::string> {"final description"});
    EXPECT_STREQ(target->Label.getValue(), "changed");
    ASSERT_TRUE(document()->undo());
    EXPECT_STRNE(target->Label.getValue(), "changed");
}

TEST_F(DocumentCollaborationBoundaryTest, transactionDescriptionLookupRenameAndClose)
{
    auto& application = App::GetApplication();
    const int id = App::Transaction::getNewID();
    const int missing = App::Transaction::getNewID();
    const auto cleanup = qScopeGuard([&] { application.abortTransaction(id); });
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto logPath = directory.filePath(QStringLiteral("transactions.log")).toStdString();
    Base::ConsoleObserverFile log(logPath.c_str());
    auto& console = Base::Console();
    auto& level = *console.getLogLevel("App");
    const auto previousLevel = level;
    console.attachObserver(&log);
    const auto restoreLogging = qScopeGuard([&] {
        console.detachObserver(&log);
        level = previousLevel;
    });
    level = FC_LOGLEVEL_LOG;
    const App::TransactionDescription temporary {
        .initiator = document(), .name = {.name = "draft", .temporary = true}
    };
    const App::TransactionDescription final {
        .initiator = document(), .name = {.name = "final", .temporary = false}
    };
    application.setTransactionDescription(App::NullTransaction, temporary);
    application.setTransactionName(App::NullTransaction, final.name);
    EXPECT_FALSE(application.transactionDescription(App::NullTransaction));
    EXPECT_FALSE(application.transactionDescription(missing));
    application.setTransactionName(missing, final.name);
    EXPECT_FALSE(application.transactionIsActive(missing));

    application.setTransactionDescription(id, temporary);
    ASSERT_TRUE(application.transactionIsActive(id));
    EXPECT_EQ(application.transactionInitiator(id), document());
    EXPECT_EQ(application.getTransactionName(id), "draft");
    EXPECT_TRUE(application.transactionTmpName(id));
    ASSERT_EQ(document()->setActiveTransaction(
                  App::TransactionName {.name = "draft", .temporary = true}, id),
              id);
    EXPECT_EQ(document()->getBookedTransactionID(), id);
    {
        App::ScopedDocumentMutation blocked(*document());
        EXPECT_THROW(application.setTransactionDescription(id, final), Base::RuntimeError);
    }
    EXPECT_EQ(application.getTransactionName(id), "draft");
    application.setTransactionName(id, final.name);
    EXPECT_EQ(application.getTransactionName(id), "final");
    EXPECT_FALSE(application.transactionTmpName(id));
    application.setTransactionName(id, temporary.name);
    application.setTransactionDescription(id, temporary);
    EXPECT_EQ(application.getTransactionName(id), "final");
    EXPECT_FALSE(application.transactionTmpName(id));
    ASSERT_TRUE(application.abortTransaction(id));
    EXPECT_FALSE(application.transactionIsActive(id));
    EXPECT_EQ(application.getTransactionName(id), "");
    EXPECT_EQ(application.transactionInitiator(id), nullptr);
    EXPECT_FALSE(application.transactionTmpName(id));
    application.setTransactionDescription(missing, {
        .initiator = document(), .name = {.name = "committed", .temporary = false}
    });
    EXPECT_TRUE(application.commitTransaction(missing));
    EXPECT_FALSE(application.transactionIsActive(missing));
    level = FC_LOGLEVEL_ERR;
    application.setTransactionDescription(missing, temporary);
    application.setTransactionName(missing, final.name);
    EXPECT_TRUE(application.abortTransaction(missing));
    EXPECT_TRUE(application.abortTransaction(missing));
    EXPECT_FALSE(application.transactionIsActive(missing));
    std::ifstream messages(logPath);
    const std::string contents((std::istreambuf_iterator<char>(messages)), {});
    EXPECT_NE(contents.find("transaction rename to 'draft'"), std::string::npos);
    EXPECT_NE(contents.find("transaction rename to 'final'"), std::string::npos);
    EXPECT_NE(contents.find("close transaction 'final' 1"), std::string::npos);
    EXPECT_NE(contents.find("close transaction 'committed' 0"), std::string::npos);
}

namespace
{

void expectTransactionRenameObserverClosesUnrelatedAndNextDocument(bool viaDescription)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument unrelated("aaRenameObserverUnrelated1065");
    ScopedApplicationDocument first("bbRenameObserverFirst1065");
    ScopedApplicationDocument next("ccRenameObserverNext1065");
    ASSERT_NE(unrelated.document, nullptr);
    ASSERT_NE(first.document, nullptr);
    ASSERT_NE(next.document, nullptr);
    auto* firstTarget = first.document->addObject<App::FeatureTest>("FirstRenameTarget");
    ASSERT_NE(firstTarget, nullptr);

    const int id = application.openGlobalTransaction(
        App::TransactionName {.name = "temporary observer", .temporary = true});
    ASSERT_NE(id, App::NullTransaction);
    const auto cleanup = qScopeGuard([&] { application.abortTransaction(id); });
    ASSERT_EQ(next.document->setActiveTransaction(
                  App::TransactionName {.name = "temporary observer", .temporary = true}, id),
              id);
    ASSERT_FALSE(next.document->hasPendingTransaction());
    firstTarget->Label.setValue("first changed");
    ASSERT_EQ(first.document->getBookedTransactionID(), id);
    ASSERT_EQ(next.document->getBookedTransactionID(), id);
    ASSERT_NE(unrelated.document->getBookedTransactionID(), id);

    bool hookFired = false;
    bool closedUnrelated = false;
    bool closedNext = false;
    {
        const std::thread::id caller = std::this_thread::get_id();
        AdmissionHook hook(
            [&] {
                if (std::this_thread::get_id() != caller || hookFired) {
                    return;
                }
                if (!first.document
                    || !first.document->collaborationService().closeAdmissionActive()) {
                    return;
                }
                hookFired = true;
                closedUnrelated = application.closeDocument(unrelated.name.c_str());
                closedNext = application.closeDocument(next.name.c_str());
            },
            true
        );
        if (viaDescription) {
            application.setTransactionDescription(
                id,
                App::TransactionDescription {
                    .initiator = first.document,
                    .name = {.name = "final observer", .temporary = false}
                }
            );
        }
        else {
            application.setTransactionName(
                id,
                App::TransactionName {.name = "final observer", .temporary = false}
            );
        }
    }

    EXPECT_TRUE(hookFired);
    EXPECT_TRUE(closedUnrelated);
    EXPECT_TRUE(closedNext);
    EXPECT_EQ(application.getDocument(unrelated.name.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(next.name.c_str()), nullptr);
    EXPECT_EQ(application.getTransactionName(id), "final observer");
    EXPECT_FALSE(application.transactionTmpName(id));
    ASSERT_TRUE(application.commitTransaction(id));
    EXPECT_EQ(first.document->getAvailableUndoNames(),
              std::vector<std::string> {"final observer"});
}

void expectTransactionRenameSkipsUnrelatedMutationScope(bool viaDescription)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument target("aaRenameBookingTarget1065");
    ScopedApplicationDocument unrelated("bbRenameBookingUnrelated1065");
    ASSERT_NE(target.document, nullptr);
    ASSERT_NE(unrelated.document, nullptr);
    auto* targetObject = target.document->addObject<App::FeatureTest>("BookingTarget");
    ASSERT_NE(targetObject, nullptr);

    const int id = application.openGlobalTransaction(
        App::TransactionName {.name = "temporary booking", .temporary = true});
    ASSERT_NE(id, App::NullTransaction);
    const auto cleanup = qScopeGuard([&] { application.abortTransaction(id); });
    targetObject->Integer.setValue(1);
    ASSERT_EQ(target.document->getBookedTransactionID(), id);
    ASSERT_NE(unrelated.document->getBookedTransactionID(), id);

    {
        App::ScopedDocumentMutation blocked(*unrelated.document);
        if (viaDescription) {
            EXPECT_NO_THROW(application.setTransactionDescription(
                id,
                App::TransactionDescription {
                    .initiator = target.document,
                    .name = {.name = "final booking", .temporary = false}
                }
            ));
        }
        else {
            EXPECT_NO_THROW(application.setTransactionName(
                id,
                App::TransactionName {.name = "final booking", .temporary = false}
            ));
        }
    }

    EXPECT_EQ(application.getTransactionName(id), "final booking");
    EXPECT_FALSE(application.transactionTmpName(id));
    ASSERT_TRUE(application.commitTransaction(id));
    EXPECT_EQ(target.document->getAvailableUndoNames(),
              std::vector<std::string> {"final booking"});
}

enum class ConcurrentTransactionAction
{
    DescriptionRename,
    Abort,
};

void expectConcurrentUnrelatedClose(ConcurrentTransactionAction action)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument unrelated("aaRenameConcurrentUnrelated1065");
    ScopedApplicationDocument target("bbRenameConcurrentTarget1065");
    ASSERT_NE(unrelated.document, nullptr);
    ASSERT_NE(target.document, nullptr);
    auto* targetObject = target.document->addObject<App::FeatureTest>("ConcurrentTarget");
    ASSERT_NE(targetObject, nullptr);

    const int id = application.openGlobalTransaction(
        App::TransactionName {.name = "temporary concurrent", .temporary = true});
    ASSERT_NE(id, App::NullTransaction);
    const auto cleanup = qScopeGuard([&] { application.abortTransaction(id); });
    targetObject->Label.setValue("changed concurrently");
    ASSERT_EQ(target.document->getBookedTransactionID(), id);
    ASSERT_NE(unrelated.document->getBookedTransactionID(), id);

    std::promise<void> start;
    std::promise<void> done;
    auto startFuture = start.get_future().share();
    auto doneFuture = done.get_future();
    const std::thread::id caller = std::this_thread::get_id();
    bool startSent = false;
    bool hookFired = false;
    bool timedOut = false;
    bool closeResult = false;
    bool transactionClosed = false;
    const auto signalStart = [&] {
        if (!startSent) {
            startSent = true;
            start.set_value();
        }
    };
    std::thread worker([&] {
        startFuture.wait();
        closeResult = application.closeDocument(unrelated.name.c_str());
        done.set_value();
    });
    auto releaseWorker = qScopeGuard([&] {
        signalStart();
        if (worker.joinable()) {
            worker.join();
        }
    });

    {
        AdmissionHook hook(
            [&] {
                if (std::this_thread::get_id() != caller || hookFired) {
                    return;
                }
                if (!target.document
                    || !target.document->collaborationService().closeAdmissionActive()) {
                    return;
                }
                hookFired = true;
                signalStart();
                if (doneFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
                    != std::future_status::ready) {
                    timedOut = true;
                }
            },
            true
        );
        switch (action) {
            case ConcurrentTransactionAction::DescriptionRename:
                application.setTransactionDescription(
                    id,
                    App::TransactionDescription {
                        .initiator = target.document,
                        .name = {.name = "final concurrent", .temporary = false}
                    }
                );
                break;
            case ConcurrentTransactionAction::Abort:
                transactionClosed = application.abortTransaction(id);
                break;
        }
    }

    signalStart();
    if (worker.joinable()) {
        worker.join();
    }
    releaseWorker.dismiss();

    EXPECT_TRUE(hookFired);
    EXPECT_FALSE(timedOut);
    EXPECT_TRUE(closeResult);
    EXPECT_EQ(application.getDocument(unrelated.name.c_str()), nullptr);
    switch (action) {
        case ConcurrentTransactionAction::DescriptionRename:
            EXPECT_EQ(application.getTransactionName(id), "final concurrent");
            EXPECT_FALSE(application.transactionTmpName(id));
            ASSERT_TRUE(application.commitTransaction(id));
            EXPECT_EQ(target.document->getAvailableUndoNames(),
                      std::vector<std::string> {"final concurrent"});
            break;
        case ConcurrentTransactionAction::Abort:
            EXPECT_TRUE(transactionClosed);
            EXPECT_FALSE(application.transactionIsActive(id));
            EXPECT_FALSE(target.document->hasPendingTransaction());
            EXPECT_EQ(target.document->getBookedTransactionID(), App::NullTransaction);
            break;
    }
}
}  // namespace

TEST_F(DocumentCollaborationBoundaryTest,
       transactionDescriptionRenameObserverClosesUnrelatedAndNextDocument)
{
    expectTransactionRenameObserverClosesUnrelatedAndNextDocument(true);
}

TEST_F(DocumentCollaborationBoundaryTest,
       transactionNameRenameObserverClosesUnrelatedAndNextDocument)
{
    expectTransactionRenameObserverClosesUnrelatedAndNextDocument(false);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionDescriptionRenameSkipsUnrelatedMutationScope)
{
    expectTransactionRenameSkipsUnrelatedMutationScope(true);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionNameRenameSkipsUnrelatedMutationScope)
{
    expectTransactionRenameSkipsUnrelatedMutationScope(false);
}

TEST_F(DocumentCollaborationBoundaryTest,
       transactionDescriptionRenameAllowsConcurrentUnrelatedClose)
{
    expectConcurrentUnrelatedClose(ConcurrentTransactionAction::DescriptionRename);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionAbortAllowsConcurrentUnrelatedClose)
{
    expectConcurrentUnrelatedClose(ConcurrentTransactionAction::Abort);
}

TEST(DocumentCollaborationBoundaryInventory, mixedPythonRouteControlsRejectMissingSafeguards)
{
    const std::string list = R"({
        if (indices.empty()) {
            ListT values {}; values.reserve(vals.size());
            for (auto* valsContent : vals) { values.push_back(getPyValue(valsContent)); }
            setValues(std::move(values)); return;
        }
        assert(vals.size() == indices.size());
        std::vector<T> values; values.reserve(vals.size());
        for (auto* value : vals) { values.push_back(getPyValue(value)); }
        atomic_change guard(*this);
        for (std::size_t i = 0; i < indices.size(); ++i) { set1Value(indices[i], values[i]); }
        guard.tryInvoke();
    })";
    const std::string link = R"({
        const auto& type = typeid(*this);
        if (!indices.empty() && (type == typeid(PropertyLinkList)
            || type == typeid(PropertyLinkListGlobal) || type == typeid(PropertyLinkListChild)
            || type == typeid(PropertyLinkListHidden))) {
            converted.push_back(getPyValue(value)); auto staged = _lValueList;
            if (index < staged.size() && staged[index] == value) { continue; }
            if (!value || !value->isAttachedToDocument()) { throw Base::ValueError(); }
            if (index == staged.size()) { staged.push_back(value); }
            else { staged[index] = value; }
        }
        inherited::setPyValues(values, indices);
    })";
    EXPECT_TRUE(listPythonRoutes(lexicallySanitized(list)));
    EXPECT_TRUE(linkPythonRoutes(lexicallySanitized(link)));
    auto replaceOnce = [](std::string text, const std::string& from, const std::string& to) {
        const auto pos = text.find(from);
        if (pos != std::string::npos) {
            text.replace(pos, from.size(), to);
        }
        return text;
    };
    const std::string delegation = "inherited::setPyValues(values, indices);";
    EXPECT_FALSE(linkPythonRoutes(lexicallySanitized(replaceOnce(link, delegation, ""))));
    EXPECT_FALSE(linkPythonRoutes(lexicallySanitized(replaceOnce(
        link, delegation, "if (false) { " + delegation + " }"))));
    auto inside = replaceOnce(link, "        }\n        " + delegation,
                              "            " + delegation + "\n        }");
    EXPECT_FALSE(linkPythonRoutes(lexicallySanitized(inside)));
    // The whole preflight enclosed by this dead branch previously passed.
    auto deadPreflight = replaceOnce(link,
        "            converted.push_back(getPyValue(value));",
        "            if (false) { converted.push_back(getPyValue(value));");
    deadPreflight = replaceOnce(deadPreflight,
        "            else { staged[index] = value; }\n        }",
        "            else { staged[index] = value; }\n            }\n        }");
    EXPECT_FALSE(linkPythonRoutes(lexicallySanitized(deadPreflight)));
    EXPECT_FALSE(listPythonRoutes(lexicallySanitized(replaceOnce(
        list, "setValues(std::move(values)); return;",
        "if (!indices.empty()) { setValues(std::move(values)); return; } return;"))));
    for (const std::string token : {"values.push_back(getPyValue(value));",
                                    "atomic_change guard(*this);",
                                    "set1Value(indices[i], values[i]);", "guard.tryInvoke();"}) {
        EXPECT_FALSE(listPythonRoutes(lexicallySanitized(replaceOnce(list, token, ""))));
        EXPECT_FALSE(listPythonRoutes(lexicallySanitized(
            replaceOnce(list, token, "if (false) { " + token + " }"))));
    }
    auto missingBracket = list;
    missingBracket.replace(missingBracket.find("guard.tryInvoke()"), 17, "");
    EXPECT_FALSE(listPythonRoutes(lexicallySanitized(missingBracket)));
    auto missingValidation = link;
    missingValidation.replace(missingValidation.find("!value->isAttachedToDocument()"),
                              std::string("!value->isAttachedToDocument()").size(), "false");
    EXPECT_FALSE(linkPythonRoutes(lexicallySanitized(missingValidation)));
}

TEST(DocumentCollaborationBoundaryInventory, everyPropertyMutatorIsBracketedRejectedOrReviewed)
{
    const auto repository = locateRepository();
    ASSERT_FALSE(repository.empty()) << "cannot locate source checkout from " << __FILE__;
    const auto appDirectory = repository / "src/App";

    const std::string mutatorName =
        R"((?:(?:set|add|append|remove|delete|clear|insert|erase|resize|reset|purge)(?:[A-Z0-9_]\w*)?|fromString|touch))";
    const std::regex sourceDefinition(
        "((?:[A-Za-z_]\\w*::)*Property[A-Za-z0-9_]*)::(" + mutatorName
        + R"()\s*\([^;{}]*\)\s*(?:const\s*)?(?:override\s*)?(?:final\s*)?(?:noexcept(?:\([^)]*\))?\s*)?\{)"
    );
    const std::regex headerDefinition(
        R"((?:^|\n)[ \t]*(?:template\s*<[^;{}]*>\s*)?(?:(?:inline|virtual|static|constexpr|consteval|explicit|friend)\s+)*(?:[A-Za-z_]\w*(?:\s*::\s*[A-Za-z_]\w*)*(?:\s*<[^;{}]*>)?(?:[ \t*&]+|\s+))()"
        + mutatorName
        + R"()\s*\([^;{}]*\)\s*(?:const\s*)?(?:override\s*)?(?:final\s*)?(?:noexcept(?:\([^)]*\))?\s*)?\{)"
    );
    std::size_t listPythonRouteCount = 0;
    std::size_t linkPythonRouteCount = 0;
    std::size_t linkPythonDefinitionCount = 0;
    std::map<std::string, std::size_t> fallbackCounts;
    std::map<std::string, std::size_t> sourceReviewedCounts;
    std::map<std::string, std::size_t> headerReviewedCounts;
    std::map<std::string, std::size_t> sourceInventory;
    std::map<std::string, std::size_t> headerInventory;
    std::map<std::string, std::size_t> lifecycleInventory;
    const std::regex lifecycleDefinition(
        R"((?:[A-Za-z_]\w*::)*Property[A-Za-z0-9_]*::(Paste|RestoreDocFile|Restore)\s*\([^;{}]*\)\s*(?:const\s*)?(?:override\s*)?(?:final\s*)?\{)"
    );

    std::vector<std::filesystem::path> sources;
    for (const auto& entry : std::filesystem::directory_iterator(appDirectory)) {
        const auto filename = entry.path().filename().string();
        if (entry.is_regular_file() && entry.path().extension() == ".cpp"
            && filename.starts_with("Property")) {
            sources.push_back(entry.path());
        }
    }
    std::ranges::sort(sources);
    ASSERT_GE(sources.size(), 8U);

    for (const auto& sourcePath : sources) {
        const std::string source = lexicallySanitized(readTextFile(sourcePath));
        ASSERT_FALSE(source.empty()) << sourcePath;
        for (std::sregex_iterator match(source.begin(), source.end(), lifecycleDefinition), end;
             match != end;
             ++match) {
            ++lifecycleInventory[sourcePath.filename().string() + ':' + (*match)[1].str()];
        }
        for (std::sregex_iterator match(source.begin(), source.end(), sourceDefinition), end;
             match != end;
             ++match) {
            const std::string category(mutatorCategory((*match)[2].str()));
            ++sourceInventory[sourcePath.filename().string() + ':' + category];
            const auto opening = static_cast<std::size_t>(match->position() + match->length() - 1);
            const auto closing = matchingBrace(source, opening);
            ASSERT_NE(closing, std::string::npos) << sourcePath << ':' << match->str();
            const std::string_view body(source.data() + opening, closing - opening + 1);
            const std::string key = sourcePath.filename().string() + ':' + (*match)[1].str()
                + "::" + (*match)[2].str();
            if (key == "PropertyLinks.cpp:PropertyLinkList::setPyValues") {
                ++linkPythonDefinitionCount;
                if (linkPythonRoutes(body)) {
                    ++linkPythonRouteCount;
                }
            }
            for (const auto& route : requiredListFallbacks) {
                if (route.key == key && containsEvidence(body, route.requiredEvidence)) {
                    ++fallbackCounts[key + ':' + std::string(route.requiredEvidence)];
                }
            }
            if (directlyBracketedOrRejected(body)) {
                continue;
            }
            const auto reviewed = std::ranges::find_if(reviewedDelegations, [&](const auto& item) {
                return item.key == key && containsEvidence(body, item.requiredEvidence);
            });
            if (reviewed == reviewedDelegations.end()) {
                ADD_FAILURE()
                    << key << " mutates or delegates without value bracketing; bracket it, reject it "
                    << "while collaboration is active, or add a narrowly reviewed delegation";
                continue;
            }
            ++sourceReviewedCounts[key + ':' + std::string(reviewed->requiredEvidence)];
        }
    }

    EXPECT_EQ(linkPythonDefinitionCount, 1U);
    EXPECT_EQ(linkPythonRouteCount, 1U) << "link Python validation or delegation changed";
    for (const auto& route : requiredListFallbacks) {
        const std::string key = std::string(route.key) + ':' + std::string(route.requiredEvidence);
        EXPECT_EQ(fallbackCounts[key], route.expectedCount)
            << "required list fallback disappeared or gained an overload: " << route.key
            << " " << route.requiredEvidence;
    }

    for (const auto& reviewed : reviewedDelegations) {
        const std::string countKey = std::string(reviewed.key) + ':'
            + std::string(reviewed.requiredEvidence);
        EXPECT_EQ(sourceReviewedCounts[countKey], reviewed.expectedCount)
            << "reviewed delegation disappeared or gained an unreviewed overload: " << reviewed.key;
    }

    std::vector<std::filesystem::path> headers;
    for (const auto& entry : std::filesystem::directory_iterator(appDirectory)) {
        const auto filename = entry.path().filename().string();
        if (entry.is_regular_file() && entry.path().extension() == ".h"
            && filename.starts_with("Property")) {
            headers.push_back(entry.path());
        }
    }
    std::ranges::sort(headers);
    ASSERT_GE(headers.size(), 8U);

    for (const auto& headerPath : headers) {
        const std::string source = lexicallySanitized(readTextFile(headerPath));
        ASSERT_FALSE(source.empty()) << headerPath;
        for (std::sregex_iterator match(source.begin(), source.end(), headerDefinition), end;
             match != end;
             ++match) {
            const std::string method = (*match)[1].str();
            const std::string category(mutatorCategory(method));
            ++headerInventory[headerPath.filename().string() + ':' + category];
            const auto opening = static_cast<std::size_t>(match->position() + match->length() - 1);
            const auto closing = matchingBrace(source, opening);
            ASSERT_NE(closing, std::string::npos) << headerPath << ':' << match->str();
            const std::string_view body(source.data() + opening, closing - opening + 1);
            if (headerPath.filename() == "Property.h" && method == "setPyValues"
                && listPythonRoutes(body)) {
                ++listPythonRouteCount;
            }
            if (directlyBracketedOrRejected(body)) {
                continue;
            }

            const std::string key = headerPath.filename().string() + ':' + method;
            const auto reviewed = std::ranges::find_if(
                reviewedHeaderDelegations,
                [&](const auto& item) {
                    return item.key == key && containsEvidence(body, item.requiredEvidence);
                }
            );
            if (reviewed == reviewedHeaderDelegations.end()) {
                ADD_FAILURE()
                    << key
                    << " is an inline mutator without ordered value bracketing, rejection, or "
                    << "a narrowly reviewed delegation";
                continue;
            }
            ++headerReviewedCounts[key + ':' + std::string(reviewed->requiredEvidence)];
        }
    }

    EXPECT_EQ(listPythonRouteCount, 1U) << "list Python delegation or indexed bracket changed";
    for (const auto& reviewed : reviewedHeaderDelegations) {
        const std::string countKey = std::string(reviewed.key) + ':'
            + std::string(reviewed.requiredEvidence);
        EXPECT_EQ(headerReviewedCounts[countKey], reviewed.expectedCount)
            << "reviewed inline delegation disappeared or gained an unreviewed overload: "
            << reviewed.key;
    }

    const auto expectExactInventory = [](const auto& observed,
                                         const auto& expected,
                                         std::string_view inventoryName) {
        for (const auto& item : expected) {
            const std::string key = std::string(item.filename) + ':'
                + std::string(item.category);
            const auto found = observed.find(key);
            const auto count = found == observed.end() ? 0U : found->second;
            EXPECT_EQ(count, item.expectedCount)
                << inventoryName << " inventory changed for " << key
                << "; review the new or removed definitions individually";
        }
        for (const auto& [key, count] : observed) {
            const auto found = std::ranges::find_if(expected, [&](const auto& item) {
                return key == std::string(item.filename) + ':' + std::string(item.category);
            });
            EXPECT_NE(found, expected.end())
                << inventoryName << " gained an unreviewed file/category " << key << " (" << count
                << " definitions)";
        }
    };
    expectExactInventory(sourceInventory, expectedSourceMutators, "out-of-line");
    expectExactInventory(headerInventory, expectedHeaderMutators, "header-defined");
    expectExactInventory(lifecycleInventory, expectedLifecycleMutators, "lifecycle writer");
}

TEST_F(DocumentCollaborationBoundaryTest, classifiedPropertyPostChangeUsesTypedRevisionOnly)
{
    auto* object = document()->addObject("App::FeatureTest", "PropertyIngress");
    ASSERT_NE(object, nullptr);

    const auto identity = App::GetApplication().collaborationRegistry().identity(*document());
    ASSERT_TRUE(identity.has_value());
    App::DocumentRevisionCursor publicationCursor {
        identity->instanceId,
        identity->lifecycleEpoch,
        0,
    };
    publicationCursor.afterSequence =
        revisions().pollPublications(publicationCursor, 0).latestSequence;
    const auto beforeWrite = captureFor(object->getNameInDocument());
    object->Label.setValue("Accepted");
    expectExactDeltasAndConflicts(beforeWrite, {0, 1, 0, 0, 0}, "Property::hasSetValue");

    const auto publications = revisions().pollPublications(publicationCursor);
    ASSERT_EQ(publications.status, App::DocumentRevisionCursorStatus::Valid);
    ASSERT_FALSE(publications.gap);
    ASSERT_EQ(publications.events.size(), 1U);
    const auto& event = publications.events.front();
    EXPECT_EQ(event.documentInstanceId, identity->instanceId);
    EXPECT_EQ(event.lifecycleEpoch, identity->lifecycleEpoch);
    ASSERT_EQ(event.changes.size(), 2U);
    const std::string expectedStableIdentity = document()->collaborationObjectIdentity(*object);
    const auto objectChange = std::ranges::find_if(event.changes, [](const auto& change) {
        return change.key.kind == App::DocumentRevisionKind::ObjectModel;
    });
    ASSERT_NE(objectChange, event.changes.end());
    EXPECT_EQ(objectChange->stableObjectIdentity, expectedStableIdentity);
    const auto propertyChange = std::ranges::find_if(event.changes, [](const auto& change) {
        return change.key
            == App::DocumentRevisionKey::objectProperty("PropertyIngress", "Label");
    });
    ASSERT_NE(propertyChange, event.changes.end());
    EXPECT_EQ(propertyChange->stableObjectIdentity, expectedStableIdentity);
    const auto serializedEvent = event.toJson();
    EXPECT_EQ(serializedEvent.find("pointer"), std::string::npos);
    EXPECT_EQ(serializedEvent.find("0x"), std::string::npos);

    const auto beforeSecondWrite = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(object->Label.setValue("Second write"));
    expectExactDeltasAndConflicts(
        beforeSecondWrite, {0, 1, 0, 0, 0}, "second Property::hasSetValue");
    EXPECT_STREQ(object->Label.getValue(), "Second write");
}

TEST_F(DocumentCollaborationBoundaryTest, dynamicPropertySchemaUsesTypedStructureRevision)
{
    auto* object = document()->addObject("App::FeatureTest", "DynamicIngress");
    ASSERT_NE(object, nullptr);

    auto before = captureFor(object->getNameInDocument());
    App::Property* property = object->addDynamicProperty("App::PropertyFloat", "DynamicValue");
    ASSERT_NE(property, nullptr);
    expectExactDeltasAndConflicts(before, {0, 0, 1, 0, 0}, "DynamicProperty add");

    before = captureFor(object->getNameInDocument());
    ASSERT_TRUE(object->renameDynamicProperty(property, "RenamedDynamicValue"));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 0, 0}, "DynamicProperty rename");

    before = captureFor(object->getNameInDocument());
    ASSERT_TRUE(object->removeDynamicProperty("RenamedDynamicValue"));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 0, 0}, "DynamicProperty remove");
}

TEST_F(DocumentCollaborationBoundaryTest, recursiveDynamicPropertyRemovalPublishesExactlyOnce)
{
    auto* object = document()->addObject("App::FeatureTest", "RecursiveDynamicRemovalIngress");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyFloat", "RecursiveValue");
    ASSERT_NE(property, nullptr);

    bool recursiveCallActive = false;
    bool recursiveCallCompleted = false;
    auto connection = App::GetApplication().signalRemoveDynamicProperty.connect(
        [&](const App::Property& removing) {
            if (&removing != property || recursiveCallActive) {
                return;
            }
            recursiveCallActive = true;
            recursiveCallCompleted = object->removeDynamicProperty("RecursiveValue");
        }
    );
    const auto before = captureFor(object->getNameInDocument());
    EXPECT_TRUE(object->removeDynamicProperty("RecursiveValue"));
    connection.disconnect();

    EXPECT_TRUE(recursiveCallCompleted);
    EXPECT_EQ(object->getPropertyByName("RecursiveValue"), nullptr);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 0, 0},
        "recursive dynamic property removal"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, documentAddAndRemoveObjectUseTypedLifecycleRevisions)
{
    const std::string objectName = "ObjectIngress";
    const auto identity = document()->collaborationIdentity();
    App::DocumentRevisionCursor cursor {
        identity.instanceId,
        identity.lifecycleEpoch,
        revisions().pollPublications(
            {identity.instanceId, identity.lifecycleEpoch, 0},
            0
        ).latestSequence,
    };
    auto before = captureFor(objectName);
    auto* object = document()->addObject("App::FeatureTest", "ObjectIngress");
    ASSERT_NE(object, nullptr);
    expectExactDeltasAndConflicts(before, {1, 0, 0, 1, 0}, "Document::addObject");

    const auto added = revisions().pollPublications(cursor);
    ASSERT_EQ(added.status, App::DocumentRevisionCursorStatus::Valid);
    ASSERT_FALSE(added.gap);
    ASSERT_EQ(added.events.size(), 1U);
    ASSERT_FALSE(added.events.front().changes.empty());
    EXPECT_EQ(
        added.events.front().changes.front().key,
        DocumentRevisionKey::objectExistence(objectName)
    );
    EXPECT_EQ(
        added.events.front().changes.front().stableObjectIdentity,
        document()->collaborationObjectIdentity(*object)
    );

    before = captureFor(objectName);
    document()->removeObject("ObjectIngress");
    expectExactDeltasAndConflicts(before, {1, 0, 0, 1, 0}, "Document::removeObject");
    EXPECT_EQ(document()->getObject("ObjectIngress"), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, creationObserverRemovalDoesNotActivateARetiredObject)
{
    auto* existing = document()->addObject("App::FeatureTest", "ExistingActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();

    const std::string objectName = "CreationRemovalProbe";
    int destructions = 0;
    bool destroyStatus = false;
    bool destroyedDuringNotification = false;
    bool removedDuringNotification = false;
    bool activePreservedDuringNotification = false;
    int activated = 0;
    bool activatedRemovedObject = false;
    auto probe = std::make_unique<DestructionCountProbeFeature>();
    probe->destructions = &destructions;
    probe->destroyStatus = &destroyStatus;
    auto* raw = probe.get();
    const auto rawAddress = reinterpret_cast<std::uintptr_t>(raw);

    auto creationConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            EXPECT_EQ(document()->getObject(objectName.c_str()), &object);
            document()->removeObject(objectName.c_str());
            removedDuringNotification =
                document()->getObject(objectName.c_str()) == nullptr;
            destroyedDuringNotification = destructions != 0;
            activePreservedDuringNotification = document()->getActiveObject() == existing;
        }
    );
    auto activationConnection = document()->signalActivatedObject.connect(
        [&](const App::DocumentObject& object) {
            ++activated;
            if (reinterpret_cast<std::uintptr_t>(&object) == rawAddress) {
                activatedRemovedObject = true;
            }
        }
    );

    document()->addObject(raw, objectName.c_str());
    probe.release();
    creationConnection.disconnect();
    activationConnection.disconnect();

    EXPECT_TRUE(removedDuringNotification);
    EXPECT_FALSE(destroyedDuringNotification)
        << "the removed object must stay alive while the creation notification runs";
    EXPECT_TRUE(activePreservedDuringNotification);
    EXPECT_EQ(destructions, 1) << "removal without an undo transaction retires the object";
    EXPECT_TRUE(destroyStatus)
        << "the retirement must keep the Destroy status for backlink teardown";
    EXPECT_EQ(activated, 0);
    EXPECT_FALSE(activatedRemovedObject);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_FALSE(document()->hasPendingTransaction());
}

TEST_F(DocumentCollaborationBoundaryTest, typedAddReturnsNullWhenObserverRemovesObject)
{
    auto creation = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (object.getNameInDocument()
                && std::string_view(object.getNameInDocument()) == "TypedCreationRemoval") {
                document()->removeObject("TypedCreationRemoval");
            }
        }
    );
    EXPECT_EQ(document()->addObject("App::FeatureTest", "TypedCreationRemoval"), nullptr);
    creation.disconnect();

    auto activation = document()->signalActivatedObject.connect(
        [&](const App::DocumentObject& object) {
            if (object.getNameInDocument()
                && std::string_view(object.getNameInDocument()) == "TypedActivationRemoval") {
                document()->removeObject("TypedActivationRemoval");
            }
        }
    );
    EXPECT_EQ(document()->addObject("App::FeatureTest", "TypedActivationRemoval"), nullptr);
    activation.disconnect();

    auto* retained = document()->addObject("App::FeatureTest", "TypedRetained");
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(document()->getObject("TypedRetained"), retained);
}

TEST_F(DocumentCollaborationBoundaryTest, pythonAttachReportsCreationObserverRemoval)
{
    Base::PyGILStateLocker gil;
    auto creation = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (object.getNameInDocument()
                && std::string_view(object.getNameInDocument()) == "PythonAttachRemoval") {
                document()->removeObject("PythonAttachRemoval");
            }
        }
    );
    Py::Object globals(PyDict_New(), true);
    Py::Object doc(Py::asObject(document()->getPyObject()));
    ASSERT_EQ(PyDict_SetItemString(globals.ptr(), "doc", doc.ptr()), 0);
    const char* script = R"PY(
class Proxy:
    def __init__(self):
        self.called = False
    def attach(self, obj):
        self.called = True
proxy = Proxy()
try:
    doc.addObject('App::FeaturePython', 'PythonAttachRemoval', objProxy=proxy, attach=True)
except RuntimeError as error:
    assert 'removed during creation notification' in str(error)
else:
    raise AssertionError('removed object was returned')
assert not proxy.called
)PY";
    PyObject* result = PyRun_String(script, Py_file_input, globals.ptr(), globals.ptr());
    if (!result) {
        PyErr_Print();
    }
    EXPECT_NE(result, nullptr);
    Py_XDECREF(result);
    creation.disconnect();
    EXPECT_EQ(document()->getObject("PythonAttachRemoval"), nullptr);

    const char* successScript = R"PY(
proxy = Proxy()
result = doc.addObject('App::FeaturePython', 'PythonAttachSuccess', objProxy=proxy, attach=True)
assert proxy.called
assert result.Name == 'PythonAttachSuccess'
)PY";
    result = PyRun_String(successScript, Py_file_input, globals.ptr(), globals.ptr());
    if (!result) {
        PyErr_Print();
    }
    EXPECT_NE(result, nullptr);
    Py_XDECREF(result);
}

TEST_F(DocumentCollaborationBoundaryTest, bulkAddReturnsNullForObjectsRemovedByLaterObserver)
{
    auto creation = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()) {
                return;
            }
            const std::string_view name(object.getNameInDocument());
            if (name == "BulkSecond") {
                document()->removeObject("BulkFirst");
            }
            else if (name == "BulkThird") {
                document()->removeObject("BulkThird");
            }
        }
    );
    const auto objects = document()->addObjects(
        "App::FeatureTest", {"BulkFirst", "BulkSecond", "BulkThird"});
    creation.disconnect();

    ASSERT_EQ(objects.size(), 3U);
    EXPECT_EQ(objects[0], nullptr);
    ASSERT_NE(objects[1], nullptr);
    EXPECT_EQ(objects[1], document()->getObject("BulkSecond"));
    EXPECT_EQ(objects[2], nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, creationObserverRemovalUnderUndoRetiresWithoutResurrection)
{
    auto* existing = document()->addObject("App::FeatureTest", "UndoActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();
    ASSERT_NE(document()->openTransaction("creation removal"), 0);

    const std::string objectName = "CreationRemovalUndoProbe";
    bool destroyed = false;
    bool destroyedDuringNotification = false;
    bool removedDuringNotification = false;
    bool activePreservedDuringNotification = false;
    int activated = 0;
    auto probe = std::make_unique<CloseDestructionProbeFeature>();
    probe->destroyed = &destroyed;
    const auto rawAddress = reinterpret_cast<std::uintptr_t>(probe.get());

    auto creationConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            EXPECT_EQ(document()->getObject(objectName.c_str()), &object);
            document()->removeObject(objectName.c_str());
            removedDuringNotification =
                document()->getObject(objectName.c_str()) == nullptr;
            destroyedDuringNotification = destroyed;
            activePreservedDuringNotification = document()->getActiveObject() == existing;
        }
    );
    auto activationConnection = document()->signalActivatedObject.connect(
        [&](const App::DocumentObject& object) {
            if (reinterpret_cast<std::uintptr_t>(&object) == rawAddress) {
                ++activated;
            }
        }
    );

    document()->addObject(probe.get(), objectName.c_str());
    probe.release();
    creationConnection.disconnect();
    activationConnection.disconnect();

    EXPECT_TRUE(removedDuringNotification);
    EXPECT_FALSE(destroyedDuringNotification)
        << "the creation record must not free the object under its observer";
    EXPECT_TRUE(activePreservedDuringNotification);
    EXPECT_TRUE(destroyed)
        << "a creation removed in the same transaction retires after the notification";
    EXPECT_EQ(activated, 0);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_TRUE(document()->hasPendingTransaction());

    document()->commitTransaction();
    EXPECT_FALSE(document()->hasPendingTransaction());
    document()->undo();
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr)
        << "undo must not resurrect the creation removed by its own notification";
    document()->redo();
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_EQ(document()->getActiveObject(), existing);
}

TEST_F(DocumentCollaborationBoundaryTest, creationObserverOpenedTransactionRetainsRemovedObjectForUndo)
{
    auto* existing = document()->addObject("App::FeatureTest", "ObserverActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();

    const std::string objectName = "CreationRemovalObserverUndoProbe";
    bool destroyed = false;
    bool removedDuringNotification = false;
    bool aliveAfterRemoval = false;
    int bookedTransaction = 0;
    int activated = 0;
    auto probe = std::make_unique<CloseDestructionProbeFeature>();
    probe->destroyed = &destroyed;
    auto* raw = probe.get();
    const auto rawAddress = reinterpret_cast<std::uintptr_t>(raw);

    auto creationConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            bookedTransaction = document()->openTransaction("observer creation removal");
            document()->removeObject(objectName.c_str());
            removedDuringNotification =
                document()->getObject(objectName.c_str()) == nullptr;
            aliveAfterRemoval = !destroyed;
        }
    );
    auto activationConnection = document()->signalActivatedObject.connect(
        [&](const App::DocumentObject& object) {
            if (reinterpret_cast<std::uintptr_t>(&object) == rawAddress) {
                ++activated;
            }
        }
    );

    document()->addObject(raw, objectName.c_str());
    probe.release();
    creationConnection.disconnect();
    activationConnection.disconnect();

    EXPECT_NE(bookedTransaction, 0);
    EXPECT_TRUE(removedDuringNotification);
    EXPECT_TRUE(aliveAfterRemoval)
        << "the observer's transaction must retain the removed object";
    EXPECT_FALSE(destroyed);
    EXPECT_EQ(activated, 0);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_TRUE(document()->hasPendingTransaction());

    document()->commitTransaction();
    ASSERT_TRUE(document()->undo()) << "undo must restore the transaction's removed object";
    EXPECT_EQ(document()->getObject(objectName.c_str()), raw);
    EXPECT_FALSE(destroyed);
    EXPECT_EQ(document()->getActiveObject(), raw);

    raw->destroyed = nullptr;
}

TEST_F(DocumentCollaborationBoundaryTest, transactionAppendObserverRemovalDoesNotActivateRetiredObject)
{
    auto* existing = document()->addObject("App::FeatureTest", "AppendActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();
    ASSERT_NE(document()->openTransaction("append observer removal"), 0);

    const std::string objectName = "TransactionAppendRemovalProbe";
    bool destroyed = false;
    bool removedDuringAppend = false;
    bool destroyedDuringAppend = false;
    int activated = 0;
    bool activatedRemovedObject = false;
    auto probe = std::make_unique<CloseDestructionProbeFeature>();
    probe->destroyed = &destroyed;
    auto* raw = probe.get();
    const auto rawAddress = reinterpret_cast<std::uintptr_t>(raw);

    auto appendConnection = document()->signalTransactionAppend.connect(
        [&](const App::DocumentObject& object, App::Transaction*) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            document()->removeObject(objectName.c_str());
            removedDuringAppend = document()->getObject(objectName.c_str()) == nullptr;
            destroyedDuringAppend = destroyed;
            EXPECT_EQ(document()->getActiveObject(), existing);
        }
    );
    auto activationConnection = document()->signalActivatedObject.connect(
        [&](const App::DocumentObject& object) {
            ++activated;
            if (reinterpret_cast<std::uintptr_t>(&object) == rawAddress) {
                activatedRemovedObject = true;
            }
        }
    );

    document()->addObject(raw, objectName.c_str());
    probe.release();
    appendConnection.disconnect();
    activationConnection.disconnect();

    EXPECT_TRUE(removedDuringAppend);
    EXPECT_FALSE(destroyedDuringAppend);
    EXPECT_TRUE(destroyed);
    EXPECT_EQ(activated, 0);
    EXPECT_FALSE(activatedRemovedObject);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);

    document()->commitTransaction();
    document()->undo();
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_EQ(document()->getActiveObject(), existing);
}

TEST_F(DocumentCollaborationBoundaryTest, clearUndosInsideCreationNotificationKeepsObjectUntilObserversReturn)
{
    auto* existing = document()->addObject("App::FeatureTest", "ClearUndoActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();

    const std::string objectName = "CreationClearUndoProbe";
    int destructions = 0;
    bool destroyStatus = false;
    bool removedDuringNotification = false;
    int destroyedBeforeClear = -1;
    int destroyedAfterClear = -1;
    int secondObserverSaw = -1;
    int bookedTransaction = 0;
    auto probe = std::make_unique<DestructionCountProbeFeature>();
    probe->destructions = &destructions;
    probe->destroyStatus = &destroyStatus;
    const auto rawAddress = reinterpret_cast<std::uintptr_t>(probe.get());

    auto firstConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            bookedTransaction = document()->openTransaction("clear during creation");
            document()->removeObject(objectName.c_str());
            removedDuringNotification =
                document()->getObject(objectName.c_str()) == nullptr;
            destroyedBeforeClear = destructions;
            document()->clearUndos();
            destroyedAfterClear = destructions;
        }
    );
    auto secondConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (reinterpret_cast<std::uintptr_t>(&object) == rawAddress) {
                secondObserverSaw = destructions;
            }
        }
    );

    document()->addObject(probe.get(), objectName.c_str());
    probe.release();
    firstConnection.disconnect();
    secondConnection.disconnect();

    EXPECT_NE(bookedTransaction, 0);
    EXPECT_TRUE(removedDuringNotification);
    EXPECT_EQ(destroyedBeforeClear, 0);
    EXPECT_EQ(destroyedAfterClear, 0)
        << "clearUndos must not destroy an object whose creation observers are still running";
    EXPECT_EQ(secondObserverSaw, 0);
    EXPECT_EQ(destructions, 1) << "the object must be destroyed exactly once, after the observers";
    EXPECT_TRUE(destroyStatus)
        << "transaction retirement must keep the Destroy status for backlink teardown";
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_FALSE(document()->hasPendingTransaction());
}

TEST_F(DocumentCollaborationBoundaryTest, nestedUndoRestorationKeepsCreationPinUntilOuterNotificationReturns)
{
    auto* existing = document()->addObject("App::FeatureTest", "NestedUndoActiveObject");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();

    const std::string objectName = "CreationNestedUndoProbe";
    int destructions = 0;
    bool nestedCreationIgnored = false;
    bool restoredByUndo = false;
    bool destroyedBeforeSecondRemoval = false;
    bool destroyedAfterSecondRemoval = false;
    bool insideCreationObserver = false;
    auto probe = std::make_unique<DestructionCountProbeFeature>();
    probe->destructions = &destructions;
    auto* raw = probe.get();

    auto creationConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (!object.getNameInDocument()
                || std::string_view(object.getNameInDocument()) != objectName) {
                return;
            }
            if (insideCreationObserver) {
                nestedCreationIgnored = true;
                return;
            }
            insideCreationObserver = true;
            EXPECT_NE(document()->openTransaction("nested undo"), 0);
            document()->removeObject(objectName.c_str());
            document()->commitTransaction();
            EXPECT_TRUE(document()->undo());
            restoredByUndo = document()->getObject(objectName.c_str()) == raw
                && destructions == 0;
            destroyedBeforeSecondRemoval = destructions != 0;
            document()->removeObject(objectName.c_str());
            destroyedAfterSecondRemoval = destructions != 0;
            insideCreationObserver = false;
        }
    );

    document()->addObject(raw, objectName.c_str());
    probe.release();
    creationConnection.disconnect();

    EXPECT_TRUE(nestedCreationIgnored);
    EXPECT_TRUE(restoredByUndo);
    EXPECT_FALSE(destroyedBeforeSecondRemoval);
    EXPECT_FALSE(destroyedAfterSecondRemoval)
        << "the nested undo must not release the outer creation notification's pin";
    EXPECT_EQ(destructions, 1);
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, ordinaryUndoObserverRemovalKeepsReplayObjectAlive)
{
    const std::string objectName = "UndoReplayCreationProbe";
    int destructions = 0;
    bool destroyStatus = false;
    auto probe = std::make_unique<DestructionCountProbeFeature>();
    probe->destructions = &destructions;
    probe->destroyStatus = &destroyStatus;
    auto* raw = probe.get();

    document()->addObject(raw, objectName.c_str());
    probe.release();
    auto* existing = document()->addObject("App::FeatureTest", "UndoReplayActive");
    ASSERT_NE(existing, nullptr);
    ASSERT_EQ(document()->getActiveObject(), existing);
    document()->clearUndos();

    ASSERT_NE(document()->openTransaction("remove for undo"), 0);
    document()->removeObject(objectName.c_str());
    document()->commitTransaction();
    ASSERT_EQ(document()->getObject(objectName.c_str()), nullptr);
    ASSERT_EQ(destructions, 0);

    bool sawCreation = false;
    bool removedDuringReplay = false;
    auto creationConnection = document()->signalNewObject.connect(
        [&](const App::DocumentObject& object) {
            if (&object != raw) {
                return;
            }
            sawCreation = true;
            document()->removeObject(objectName.c_str());
            removedDuringReplay = document()->getObject(objectName.c_str()) == nullptr;
        }
    );

    const bool undone = document()->undo();
    creationConnection.disconnect();

    EXPECT_TRUE(undone);
    EXPECT_TRUE(sawCreation);
    EXPECT_TRUE(removedDuringReplay);
    EXPECT_EQ(destructions, 1) << "the replayed creation must be destroyed exactly once";
    EXPECT_TRUE(destroyStatus)
        << "replay retirement must keep the Destroy status for backlink teardown";
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    EXPECT_EQ(document()->getActiveObject(), existing);
    EXPECT_FALSE(document()->hasPendingTransaction());

    document()->clearUndos();
    EXPECT_FALSE(document()->undo());

    auto* later = document()->addObject("App::FeatureTest", "UndoReplayAftercare");
    ASSERT_NE(later, nullptr);
    document()->clearUndos();
    ASSERT_NE(document()->openTransaction("after replay"), 0);
    document()->removeObject("UndoReplayAftercare");
    document()->commitTransaction();
    ASSERT_TRUE(document()->undo()) << "ordinary undo must still work after replay retirement";
    EXPECT_EQ(document()->getObject("UndoReplayAftercare"), later);
}

TEST_F(DocumentCollaborationBoundaryTest, cancelObjectNewOnlyDropsCreationRecords)
{
    App::FeatureTest object;
    App::Transaction transaction;

    EXPECT_FALSE(transaction.cancelObjectNew(&object));
    transaction.addObjectChange(&object, &object.Label);
    ASSERT_TRUE(transaction.hasObject(&object));
    EXPECT_FALSE(transaction.isObjectNew(&object));
    EXPECT_FALSE(transaction.cancelObjectNew(&object));
    EXPECT_TRUE(transaction.hasObject(&object));

    transaction.addObjectDel(&object);
    ASSERT_TRUE(transaction.isObjectNew(&object));
    EXPECT_TRUE(transaction.cancelObjectNew(&object));
    EXPECT_FALSE(transaction.hasObject(&object));
    EXPECT_FALSE(transaction.cancelObjectNew(&object));
}

TEST_F(DocumentCollaborationBoundaryTest, undoRetainedRemovedObjectWritesDoNotPublish)
{
    const std::string objectName = "UndoRetainedRemovalIngress";
    auto* object = document()->addObject("App::FeatureTest", objectName.c_str());
    ASSERT_NE(object, nullptr);
    document()->clearUndos();
    document()->openTransaction("retain removed object");
    document()->removeObject(objectName.c_str());
    document()->commitTransaction();
    ASSERT_EQ(document()->getObject(objectName.c_str()), nullptr);
    ASSERT_FALSE(object->isAttachedToDocument());

    const auto before = captureFor(objectName);
    EXPECT_NO_THROW(object->Label.setValue("Detached mutation"));
    EXPECT_STREQ(object->Label.getValue(), "Detached mutation");
    EXPECT_NE(object->addDynamicProperty("App::PropertyString", "DetachedSchema"), nullptr);
    EXPECT_TRUE(object->removeDynamicProperty("DetachedSchema"));
    EXPECT_EQ(revisions().capture(dependencyKeysFor(objectName)), before);
}

TEST_F(DocumentCollaborationBoundaryTest, directContainerMembershipUsesTypedStructureRevisions)
{
    auto* group = document()->addObject<App::DocumentObjectGroup>("ContainerIngress");
    auto* child = document()->addObject("App::FeatureTest", "ContainerChild");
    ASSERT_NE(group, nullptr);
    ASSERT_NE(child, nullptr);

    auto before = captureFor(group->getNameInDocument());
    ASSERT_FALSE(group->addObject(child).empty());
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "direct group/container add");

    before = captureFor(group->getNameInDocument());
    ASSERT_FALSE(group->removeObject(child).empty());
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "direct group/container remove");
}

TEST_F(DocumentCollaborationBoundaryTest, recomputeResultClassifiesKnownAndUnknownProperties)
{
    auto* feature = document()->addObject<App::FeatureTest>("RecomputeIngress");
    ASSERT_NE(feature, nullptr);
    feature->touch();
    const int executionsBefore = feature->ExecCount.getValue();
    const auto before = captureFor(feature->getNameInDocument());

    const int recomputeResult = document()->recompute();
    const char* diagnostic = document()->getErrorDescription(feature);
    ASSERT_GT(recomputeResult, 0) << (diagnostic ? diagnostic : "no recompute diagnostic");

    EXPECT_GT(feature->ExecCount.getValue(), executionsBefore)
        << (diagnostic ? diagnostic : "no recompute diagnostic");
    // One recompute publishes one model revision and one unknown-model
    // revision. The larger counts this expected before were the detached
    // venue's archive round-trip publishing several times for a single
    // recompute; an ordinary recompute now executes on the owner thread and
    // publishes once. This is the same delta the failure path asserts in
    // errorOnlyFeatureRecomputePublishesEveryAttempt, so a recompute costs the
    // same revisions whether it succeeds or raises.
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "recompute output writes");
}

TEST_F(DocumentCollaborationBoundaryTest,
       structuredFailedRecomputeCommitsOnlyAuthorizedFailureEffects)
{
    auto* feature =
        document()->addObject<App::FeatureTestException>("StructuredFailureIngress");
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->isValid());
    feature->touch();

    const auto modelKey = DocumentRevisionKey::objectModel(feature->getNameInDocument());
    const auto unknownKey = DocumentRevisionKey::unknownModelMutation();
    const auto execCountKey = DocumentRevisionKey::objectProperty(
        feature->getNameInDocument(), "ExecCount");
    const auto execResultKey = DocumentRevisionKey::objectProperty(
        feature->getNameInDocument(), "ExecResult");
    const auto modelBefore = revisions().current(modelKey);
    const auto unknownBefore = revisions().current(unknownKey);
    const auto execCountBefore = revisions().current(execCountKey);
    const auto execResultBefore = revisions().current(execResultKey);
    const auto identity = document()->collaborationIdentity();
    App::DocumentRevisionCursor cursor {
        identity.instanceId,
        identity.lifecycleEpoch,
        revisions().pollPublications(
            {identity.instanceId, identity.lifecycleEpoch, 0}, 0).latestSequence,
    };

    auto handle = document()->recomputeAsync({feature});
    ASSERT_NE(handle, nullptr);
    const auto snapshot = handle->wait(tests::scaledTimeout(std::chrono::seconds(30)));
    ASSERT_TRUE(snapshot.terminal()) << snapshot.diagnostic;
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::PartialFailure)
        << snapshot.diagnostic;
    EXPECT_EQ(snapshot.completedFeatures, 0U);
    EXPECT_EQ(snapshot.failedFeatures, 1U);
    ASSERT_EQ(snapshot.features.size(), 1U);
    EXPECT_EQ(snapshot.features.front().state,
              App::DocumentRecomputeFeatureState::Failed);
    EXPECT_FALSE(snapshot.features.front().diagnostic.empty());
    EXPECT_FALSE(feature->isValid());
    EXPECT_TRUE(feature->mustRecompute());

    EXPECT_EQ(revisions().current(modelKey), modelBefore + 1);
    EXPECT_EQ(revisions().current(unknownKey), unknownBefore + 1);
    EXPECT_EQ(revisions().current(execCountKey), execCountBefore);
    EXPECT_EQ(revisions().current(execResultKey), execResultBefore);

    const auto publications = revisions().pollPublications(cursor);
    ASSERT_EQ(publications.status, App::DocumentRevisionCursorStatus::Valid);
    ASSERT_FALSE(publications.gap);
    ASSERT_EQ(publications.events.size(), 1U);
    ASSERT_EQ(publications.events.front().changes.size(), 2U);
    EXPECT_NE(std::ranges::find(publications.events.front().changes,
                                modelKey,
                                &App::DocumentRevisionChange::key),
              publications.events.front().changes.end());
    EXPECT_NE(std::ranges::find(publications.events.front().changes,
                                unknownKey,
                                &App::DocumentRevisionChange::key),
              publications.events.front().changes.end());
    EXPECT_EQ(std::ranges::find_if(publications.events.front().changes,
                  [](const auto& change) {
                      return change.key.kind
                          == App::DocumentRevisionKind::ObjectProperty;
                  }),
              publications.events.front().changes.end());
}

TEST_F(DocumentCollaborationBoundaryTest, errorOnlyFeatureRecomputePublishesEveryAttempt)
{
    auto* feature = document()->addObject<App::FeatureTestException>("ErrorRecomputeIngress");
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->isValid());

    auto before = captureFor(feature->getNameInDocument());
    EXPECT_FALSE(document()->recomputeFeature(feature, false));
    EXPECT_FALSE(feature->isValid());
    expectExactDeltasAndConflicts(
        before,
        {0, 1, 0, 0, 1},
        "error-only feature recompute"
    );

    before = captureFor(feature->getNameInDocument());
    feature->purgeError();
    EXPECT_TRUE(feature->isValid());
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "purge recompute error");

    before = captureFor(feature->getNameInDocument());
    EXPECT_FALSE(document()->recomputeFeature(feature, false));
    EXPECT_FALSE(feature->isValid());
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "second error recompute");
}

TEST_F(DocumentCollaborationBoundaryTest, propertyStatusMutationIsStructuralAndExactlyRevisioned)
{
    auto* object = document()->addObject("App::FeatureTest", "PropertyStatusIngress");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyFloat", "StatusValue");
    ASSERT_NE(property, nullptr);
    const auto before = captureFor(object->getNameInDocument());

    property->setStatus(App::Property::Hidden, true);

    expectExactDeltasAndConflicts(before, {0, 0, 1, 0, 0}, "Property::setStatusValue");
}

TEST_F(DocumentCollaborationBoundaryTest, freezeStatePublishesForEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "FreezeIngress");
    ASSERT_NE(object, nullptr);

    const auto beforeFreeze = captureFor(object->getNameInDocument());
    object->freeze();
    EXPECT_TRUE(object->isFreezed());
    const auto afterFreeze = captureFor(object->getNameInDocument());
    EXPECT_EQ(afterFreeze[1].revision, beforeFreeze[1].revision + 1);
    EXPECT_GT(afterFreeze[4].revision, beforeFreeze[4].revision);

    object->unfreeze(true);
    EXPECT_FALSE(object->isFreezed());
    const auto afterUnfreeze = captureFor(object->getNameInDocument());
    EXPECT_EQ(afterUnfreeze[1].revision, afterFreeze[1].revision + 1);
    EXPECT_GT(afterUnfreeze[4].revision, afterFreeze[4].revision);

    const auto beforeSecondFreeze = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(object->freeze());
    EXPECT_TRUE(object->isFreezed());
    expectExactDeltasAndConflicts(
        beforeSecondFreeze, {0, 1, 0, 0, 1}, "second freeze mutation");
}

TEST_F(DocumentCollaborationBoundaryTest, pythonRecomputeStatusIngressPublishesEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "PythonStatusIngress");
    ASSERT_NE(object, nullptr);
    Base::PyGILStateLocker gil;
    // getPyObject() returns a new reference; the handle releases it.
    Py::Object pythonHandle(object->getPyObject(), true);
    auto* pythonObject = static_cast<App::DocumentObjectPy*>(pythonHandle.ptr());
    ASSERT_NE(pythonObject, nullptr);

    auto before = captureFor(object->getNameInDocument());
    pythonObject->setNoTouch(Py::Boolean(true));
    EXPECT_TRUE(object->testStatus(App::ObjectStatus::NoTouch));
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "Python NoTouch status");

    Py::Tuple noArguments;
    before = captureFor(object->getNameInDocument());
    Py::Object touchResult(pythonObject->touch(noArguments.ptr()), true);
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "Python object touch");

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(pythonObject->setNoTouch(Py::Boolean(false)));
    EXPECT_FALSE(object->testStatus(App::ObjectStatus::NoTouch));
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 1}, "Python NoTouch clear");
}

TEST_F(DocumentCollaborationBoundaryTest, dynamicExtensionPublishesForEveryObject)
{
    auto* object = document()->addObject("App::FeatureTest", "DynamicExtensionIngress");
    ASSERT_NE(object, nullptr);
    const auto extensionType = Base::Type::fromName("App::GroupExtensionPython");
    ASSERT_FALSE(extensionType.isBad());
    ASSERT_FALSE(object->hasExtension(extensionType, false));

    Base::PyGILStateLocker gil;
    Py::Object pythonObject(object->getPyObject(), true);
    Py::Tuple args(1);
    args.setItem(0, Py::String("App::GroupExtensionPython"));
    auto before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(pythonObject.callMemberFunction("addExtension", args));
    ASSERT_TRUE(object->hasExtension(extensionType, false));
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 0, 1},
        "ExtensionContainerPy::addExtension"
    );

    auto* second = document()->addObject("App::FeatureTest", "SecondExtensionIngress");
    ASSERT_NE(second, nullptr);
    Py::Object secondPython(second->getPyObject(), true);
    before = captureFor(second->getNameInDocument());
    EXPECT_NO_THROW(secondPython.callMemberFunction("addExtension", args));
    EXPECT_TRUE(second->hasExtension(extensionType, false));
    expectExactDeltasAndConflicts(
        before, {0, 0, 1, 0, 1}, "second ExtensionContainerPy::addExtension");
}

TEST_F(DocumentCollaborationBoundaryTest, pythonObjectPublicSettersAreBracketedAndExactlyRevisioned)
{
    auto* object = document()->addObject("App::FeatureTest", "PythonPropertyIngress");
    ASSERT_NE(object, nullptr);
    auto* property = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "PythonValue")
    );
    ASSERT_NE(property, nullptr);

    Base::PyGILStateLocker gil;
    Py::List first;
    first.append(Py::Long(1));
    auto before = captureFor(object->getNameInDocument());
    property->setValue(first);
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "PropertyPythonObject::setValue");

    Py::List second;
    second.append(Py::Long(2));
    before = captureFor(object->getNameInDocument());
    property->setPyObject(second.ptr());
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "PropertyPythonObject::setPyObject");

    before = captureFor(object->getNameInDocument());
    property->fromString("[3, 4]");
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "PropertyPythonObject::fromString");

    before = captureFor(object->getNameInDocument());
    const auto valueBeforeMalformedInput = property->toString();
    property->fromString("{");
    EXPECT_EQ(property->toString(), valueBeforeMalformedInput);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before)
        << "malformed input rejected before mutation must not publish";

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(property->fromString("[5]"));
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "second fromString");
    EXPECT_EQ(property->toString(), "[5]");
}

TEST_F(DocumentCollaborationBoundaryTest, pythonObjectDocFileRestorePublishesExactlyOnce)
{
    auto* object = document()->addObject("App::FeatureTest", "PythonRestoreIngress");
    ASSERT_NE(object, nullptr);
    auto* property = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "PythonValue")
    );
    ASSERT_NE(property, nullptr);

    std::istringstream validInput("[7, 8]");
    Base::Reader validReader(validInput, "PythonValue", 1);
    auto before = captureFor(object->getNameInDocument());
    property->RestoreDocFile(validReader);
    EXPECT_EQ(property->toString(), "[7, 8]");
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "PropertyPythonObject::RestoreDocFile"
    );

    std::istringstream invalidInput("{");
    Base::Reader invalidReader(invalidInput, "PythonValue", 1);
    before = captureFor(object->getNameInDocument());
    property->RestoreDocFile(invalidReader);
    EXPECT_EQ(property->toString(), "[7, 8]");
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);
}

TEST_F(DocumentCollaborationBoundaryTest, pythonObjectInPlaceExposureFailsClosedForPreparation)
{
    ASSERT_TRUE(document()->collaborationPreparationSupported());
    auto* object = document()->addObject("App::FeatureTest", "PythonInPlaceIngress");
    ASSERT_NE(object, nullptr);
    auto* property = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "PythonValue")
    );
    ASSERT_NE(property, nullptr);
    EXPECT_FALSE(document()->collaborationPreparationSupported());

    Base::PyGILStateLocker gil;
    Py::List initial;
    initial.append(Py::Long(1));
    property->setValue(initial);

    const auto valueBefore = property->toString();
    const auto revisionsBefore = captureFor(object->getNameInDocument());
    Py::List exposed(property->getValue());
    exposed.append(Py::Long(99));

    EXPECT_NE(property->toString(), valueBefore)
        << "the regression fixture must exercise the mutable in-place exposure";
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), revisionsBefore);
    EXPECT_FALSE(document()->collaborationPreparationSupported())
        << "an unobservable in-place Python mutation must keep prepared edits disabled";

    const auto beforeRemove = captureFor(object->getNameInDocument());
    ASSERT_TRUE(object->removeDynamicProperty("PythonValue"));
    expectExactDeltasAndConflicts(
        beforeRemove,
        {0, 0, 1, 0, 0},
        "remove PropertyPythonObject fail-closed marker"
    );
    EXPECT_TRUE(document()->collaborationPreparationSupported());
}

TEST_F(DocumentCollaborationBoundaryTest, directStatusAndListStorageWritersAreExactlyRevisioned)
{
    auto* object = document()->addObject("App::FeatureTest", "HostileIngress");
    ASSERT_NE(object, nullptr);
    auto* list = dynamic_cast<App::PropertyLinkList*>(
        object->addDynamicProperty("App::PropertyLinkList", "DirectList")
    );
    ASSERT_NE(list, nullptr);
    auto* target = document()->addObject("App::FeatureTest", "DirectListTarget");
    auto* replacement = document()->addObject("App::FeatureTest", "DirectListReplacement");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(replacement, nullptr);

    auto before = captureFor(object->getNameInDocument());
    EXPECT_THROW(list->set1Value(-2, target), Base::RuntimeError);
    EXPECT_EQ(list->getSize(), 0);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);
    const auto initialTargetInList = target->getInList();
    EXPECT_TRUE(std::ranges::find(initialTargetInList, object) == initialTargetInList.end());

    before = captureFor(object->getNameInDocument());
    EXPECT_THROW(list->setSize(-1), Base::ValueError);
    EXPECT_EQ(list->getSize(), 0);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);

    before = captureFor(object->getNameInDocument());
    list->set1Value(-1, target);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 1, 0},
        "PropertyLinkList::set1Value"
    );
    ASSERT_EQ(list->getSize(), 1);
    ASSERT_EQ((*list)[0], target);

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(object->setPropertyStatus(App::Property::Hidden, true));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 0, 0}, "direct property status");

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(list->setSize(2));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "direct link-list resize");
    EXPECT_EQ(list->getSize(), 2);

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(list->set1Value(0, replacement));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "direct link-list replace");
    ASSERT_EQ((*list)[0], replacement);

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(list->setValues(std::vector<App::DocumentObject*> {target}));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "direct link-list values");
    ASSERT_EQ((*list)[0], target);
    const auto targetInList = target->getInList();
    const auto replacementInList = replacement->getInList();
    EXPECT_TRUE(std::ranges::find(targetInList, object) != targetInList.end());
    EXPECT_TRUE(std::ranges::find(replacementInList, object) == replacementInList.end());
}

TEST_F(DocumentCollaborationBoundaryTest, directLinkResetPublishesExactlyOnceEveryTime)
{
    auto* object = document()->addObject("App::FeatureTest", "DirectLinkResetIngress");
    auto* target = document()->addObject("App::FeatureTest", "DirectLinkResetTarget");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyLink*>(
        object->addDynamicProperty("App::PropertyLink", "DirectLink")
    );
    ASSERT_NE(link, nullptr);
    link->setValue(target);

    auto before = captureFor(object->getNameInDocument());
    link->resetLink();
    EXPECT_EQ(link->getValue(), nullptr);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 1, 0},
        "PropertyLink::resetLink"
    );

    link->setValue(target);
    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(link->resetLink());
    EXPECT_EQ(link->getValue(), nullptr);
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "second PropertyLink::resetLink");
}

TEST_F(DocumentCollaborationBoundaryTest, directXLinkSubValuesPublishEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "DirectXLinkSubIngress");
    auto* target = document()->addObject("App::FeatureTest", "DirectXLinkSubTarget");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        object->addDynamicProperty("App::PropertyXLink", "DirectXLink")
    );
    ASSERT_NE(link, nullptr);
    link->setValue(target);

    auto before = captureFor(object->getNameInDocument());
    link->setSubValues(std::vector<std::string> {"Face1"});
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 1, 0},
        "PropertyXLink::setSubValues"
    );
    ASSERT_EQ(link->getSubValues(), (std::vector<std::string> {"Face1"}));

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(link->setSubValues(std::vector<std::string> {"Face2"}));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "second XLink sub-values");
    EXPECT_EQ(link->getSubValues(), (std::vector<std::string> {"Face2"}));
}

TEST_F(DocumentCollaborationBoundaryTest, existingXLinkSubListAddPublishesEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "XLinkSubListIngress");
    auto* target = document()->addObject("App::FeatureTest", "XLinkSubListTarget");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(target, nullptr);
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        object->addDynamicProperty("App::PropertyXLinkSubList", "DirectXLinks")
    );
    ASSERT_NE(links, nullptr);
    links->addValue(target, std::vector<std::string> {"Face1"}, false);

    auto before = captureFor(object->getNameInDocument());
    links->addValue(target, std::vector<std::string> {"Face2"}, false);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 1, 1, 0},
        "PropertyXLinkSubList::addValue existing link"
    );
    ASSERT_EQ(
        links->getSubValues(target),
        (std::vector<std::string> {"Face1", "Face2"})
    );

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(links->addValue(target, std::vector<std::string> {"Face3"}, false));
    expectExactDeltasAndConflicts(before, {0, 0, 1, 1, 0}, "third XLinkSubList value");
    EXPECT_EQ(
        links->getSubValues(target),
        (std::vector<std::string> {"Face1", "Face2", "Face3"})
    );
}

TEST_F(DocumentCollaborationBoundaryTest, xLinkSubListRejectsInvalidEndpointsWithoutMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "XLinkValidationIngress");
    auto* first = document()->addObject("App::FeatureTest", "XLinkValidationFirst");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(first, nullptr);
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        object->addDynamicProperty("App::PropertyXLinkSubList", "ValidatedXLinks")
    );
    ASSERT_NE(links, nullptr);
    links->append(first);
    ASSERT_EQ(links->getSize(), 1);

    auto unattached = std::make_unique<App::FeatureTest>();
    const auto before = captureFor(object->getNameInDocument());
    const auto valuesBefore = links->getValues();

    EXPECT_THROW(links->append(unattached.get()), Base::ValueError);
    EXPECT_EQ(links->getValues(), valuesBefore);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);

    EXPECT_THROW(
        links->setValues(std::vector<App::DocumentObject*> {first, unattached.get()}),
        Base::ValueError
    );
    EXPECT_EQ(links->getValues(), valuesBefore);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);

    EXPECT_THROW(
        links->set1Value(-1, unattached.get(), std::vector<std::string> {"Face1"}),
        Base::ValueError
    );
    EXPECT_EQ(links->getValues(), valuesBefore);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);

    EXPECT_THROW(links->appendPair(first, unattached.get()), Base::ValueError);
    EXPECT_EQ(links->getValues(), valuesBefore);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);
}

TEST_F(DocumentCollaborationBoundaryTest, listResizeAndNestedAppendPublishExactlyOnce)
{
    auto* object = document()->addObject("App::FeatureTest", "ListMutationIngress");
    ASSERT_NE(object, nullptr);
    auto* list = dynamic_cast<App::PropertyIntegerList*>(
        object->addDynamicProperty("App::PropertyIntegerList", "DynamicIntegerList")
    );
    ASSERT_NE(list, nullptr);

    auto before = captureFor(object->getNameInDocument());
    EXPECT_THROW(list->setSize(-1), Base::ValueError);
    EXPECT_EQ(list->getSize(), 0);
    EXPECT_EQ(revisions().capture(dependencyKeysFor(*object)), before);

    before = captureFor(object->getNameInDocument());
    list->setSize(1);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "PropertyListsT::setSize direct resize"
    );
    ASSERT_EQ(list->getSize(), 1);

    before = captureFor(object->getNameInDocument());
    list->set1Value(-1, 42);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "PropertyListsT::set1Value nested setSize append"
    );
    ASSERT_EQ(list->getSize(), 2);
    EXPECT_EQ((*list)[1], 42);

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(list->setSize(3));
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "second direct resize");
    EXPECT_EQ(list->getSize(), 3);

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(list->set1Value(-1, 99));
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "second nested append");
    EXPECT_EQ(list->getSize(), 4);
    EXPECT_EQ((*list)[3], 99);
}

TEST_F(DocumentCollaborationBoundaryTest, throwingPropertyObserverPublishesOnceAndGuardRecovers)
{
    auto* object = document()->addObject("App::FeatureTest", "ThrowingObserverIngress");
    ASSERT_NE(object, nullptr);
    auto* list = dynamic_cast<App::PropertyIntegerList*>(
        object->addDynamicProperty("App::PropertyIntegerList", "ObservedList")
    );
    ASSERT_NE(list, nullptr);

    auto connection = document()->signalChangedObject.connect(
        [&](const App::DocumentObject& changedObject, const App::Property& changedProperty) {
            if (&changedObject == object && &changedProperty == list) {
                throw Base::RuntimeError("intentional observer failure");
            }
        }
    );
    auto before = captureFor(object->getNameInDocument());
    EXPECT_THROW(list->set1Value(-1, 42), Base::RuntimeError);
    connection.disconnect();
    ASSERT_EQ(list->getSize(), 1);
    EXPECT_EQ((*list)[0], 42);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "throwing property observer"
    );

    before = captureFor(object->getNameInDocument());
    list->set1Value(-1, 43);
    ASSERT_EQ(list->getSize(), 2);
    EXPECT_EQ((*list)[1], 43);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "atomic property guard after observer failure"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, touchPublishesBeforeThrowingObserver)
{
    auto* object = document()->addObject("App::FeatureTest", "TouchIngress");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyInteger", "TouchValue");
    ASSERT_NE(property, nullptr);

    auto connection = document()->signalChangedObject.connect(
        [&](const App::DocumentObject& changedObject, const App::Property& changedProperty) {
            if (&changedObject == object && &changedProperty == property) {
                throw Base::RuntimeError("intentional touch observer failure");
            }
        }
    );
    auto before = captureFor(object->getNameInDocument());
    EXPECT_THROW(property->touch(), Base::RuntimeError);
    connection.disconnect();
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 0}, "throwing touch observer");
}

TEST_F(DocumentCollaborationBoundaryTest, directPropertyPurgePublishesEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "PropertyPurgeIngress");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyInteger", "PurgeValue");
    ASSERT_NE(property, nullptr);

    property->touch();
    ASSERT_TRUE(property->isTouched());
    auto before = captureFor(object->getNameInDocument());
    property->purgeTouched();
    EXPECT_FALSE(property->isTouched());
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 0}, "Property::purgeTouched");

    property->touch();
    ASSERT_TRUE(property->isTouched());
    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(property->purgeTouched());
    EXPECT_FALSE(property->isTouched());
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 0}, "second property purge");
}

TEST_F(DocumentCollaborationBoundaryTest, materialListAppendPublishesOnceAfterFinalState)
{
    auto* object = document()->addObject("App::FeatureTest", "MaterialListIngress");
    ASSERT_NE(object, nullptr);
    auto* materials = dynamic_cast<App::PropertyMaterialList*>(
        object->addDynamicProperty("App::PropertyMaterialList", "Materials")
    );
    ASSERT_NE(materials, nullptr);
    ASSERT_EQ(materials->getSize(), 1);

    int observerCalls = 0;
    bool observerSawFinalState = false;
    auto connection = document()->signalChangedObject.connect(
        [&](const App::DocumentObject& changedObject, const App::Property& changedProperty) {
            if (&changedObject == object && &changedProperty == materials) {
                ++observerCalls;
                observerSawFinalState = materials->getSize() == 2;
            }
        }
    );
    const auto before = captureFor(object->getNameInDocument());
    materials->setDiffuseColor(-1, Base::Color(0.25F, 0.5F, 0.75F));
    connection.disconnect();

    EXPECT_EQ(materials->getSize(), 2);
    EXPECT_EQ(observerCalls, 1);
    EXPECT_TRUE(observerSawFinalState);
    expectExactDeltasAndConflicts(
        before,
        {0, 0, 0, 0, 1},
        "PropertyMaterialList append"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, typedUndoRedoAndAbortAdvanceModelWithoutWildcard)
{
    auto* object = document()->addObject("App::FeatureTest", "TransactionIngress");
    ASSERT_NE(object, nullptr);
    document()->clearUndos();
    const auto modelKey = DocumentRevisionKey::objectModel(object->getNameInDocument());
    const auto structureKey = DocumentRevisionKey::objectStructure(object->getNameInDocument());
    const auto structureBefore = revisions().current(structureKey);

    const std::string originalLabel = object->Label.getValue();
    const auto preparedBeforeEdit = revisions().capture({modelKey, wildcardKey()});
    const auto modelBeforeEdit = revisions().current(modelKey);
    const auto revisionBeforeEdit = wildcardRevision();

    document()->openTransaction("collaboration edit");
    object->Label.setValue("Edited");
    document()->commitTransaction();
    const auto modelAfterEdit = revisions().current(modelKey);
    const auto revisionAfterEdit = wildcardRevision();
    EXPECT_GT(modelAfterEdit, modelBeforeEdit);
    EXPECT_EQ(revisionAfterEdit, revisionBeforeEdit);
    auto conflicts = revisions().validate(preparedBeforeEdit);
    ASSERT_EQ(conflicts.size(), 1U);
    EXPECT_EQ(conflicts[0].expected, modelBeforeEdit);
    EXPECT_EQ(conflicts[0].current, modelAfterEdit);

    const auto preparedBeforeUndo = revisions().capture({modelKey, wildcardKey()});
    ASSERT_TRUE(document()->undo());
    const auto modelAfterUndo = revisions().current(modelKey);
    const auto revisionAfterUndo = wildcardRevision();
    EXPECT_GT(modelAfterUndo, modelAfterEdit);
    EXPECT_EQ(revisionAfterUndo, revisionAfterEdit);
    EXPECT_STREQ(object->Label.getValue(), originalLabel.c_str());
    EXPECT_EQ(revisions().validate(preparedBeforeUndo).size(), 1U);
    EXPECT_FALSE(revisions().validate(preparedBeforeEdit).empty());

    const auto preparedBeforeRedo = revisions().capture({modelKey, wildcardKey()});
    ASSERT_TRUE(document()->redo());
    const auto modelAfterRedo = revisions().current(modelKey);
    const auto revisionAfterRedo = wildcardRevision();
    EXPECT_GT(modelAfterRedo, modelAfterUndo);
    EXPECT_EQ(revisionAfterRedo, revisionAfterUndo);
    EXPECT_STREQ(object->Label.getValue(), "Edited");
    EXPECT_EQ(revisions().validate(preparedBeforeRedo).size(), 1U);
    EXPECT_FALSE(revisions().validate(preparedBeforeEdit).empty());

    const auto preparedBeforeAbortSequence = revisions().capture({modelKey, wildcardKey()});
    document()->openTransaction("collaboration abort");
    object->Label.setValue("AbortedValue");
    const auto modelDuringAbortedEdit = revisions().current(modelKey);
    const auto revisionDuringAbortedEdit = wildcardRevision();
    EXPECT_GT(modelDuringAbortedEdit, modelAfterRedo);
    EXPECT_EQ(revisionDuringAbortedEdit, revisionAfterRedo);
    document()->abortTransaction();
    const auto modelAfterAbort = revisions().current(modelKey);
    const auto revisionAfterAbort = wildcardRevision();
    EXPECT_GT(modelAfterAbort, modelDuringAbortedEdit);
    EXPECT_EQ(revisionAfterAbort, revisionDuringAbortedEdit);
    EXPECT_STREQ(object->Label.getValue(), "Edited");
    EXPECT_EQ(revisions().validate(preparedBeforeAbortSequence).size(), 1U);
    EXPECT_EQ(revisions().current(structureKey), structureBefore);

    const std::array publishedWildcard {
        revisionBeforeEdit,
        revisionAfterEdit,
        revisionAfterUndo,
        revisionAfterRedo,
        revisionDuringAbortedEdit,
        revisionAfterAbort,
    };
    const std::array publishedModel {
        modelBeforeEdit,
        modelAfterEdit,
        modelAfterUndo,
        modelAfterRedo,
        modelDuringAbortedEdit,
        modelAfterAbort,
    };
    for (std::size_t i = 1; i < publishedWildcard.size(); ++i) {
        EXPECT_EQ(publishedWildcard[i], publishedWildcard[i - 1])
            << "typed label mutation unexpectedly advanced the wildcard at step " << i;
        EXPECT_GT(publishedModel[i], publishedModel[i - 1])
            << "object-model revision ABA at step " << i;
    }
}

TEST_F(DocumentCollaborationBoundaryTest, typedDynamicSchemaUndoRedoAndAbortAdvanceStructureOnly)
{
    auto* object = document()->addObject("App::FeatureTest", "StructureTransactionIngress");
    ASSERT_NE(object, nullptr);
    document()->clearUndos();
    const auto structureKey = DocumentRevisionKey::objectStructure(object->getNameInDocument());
    const auto modelKey = DocumentRevisionKey::objectModel(object->getNameInDocument());
    const auto documentStructureKey = DocumentRevisionKey::documentStructure();
    const auto modelBefore = revisions().current(modelKey);
    const auto documentStructureBefore = revisions().current(documentStructureKey);

    const auto preparedBeforeEdit = revisions().capture({structureKey, wildcardKey()});
    const auto structureBeforeEdit = revisions().current(structureKey);
    const auto wildcardBeforeEdit = wildcardRevision();
    document()->openTransaction("dynamic schema edit");
    ASSERT_NE(object->addDynamicProperty("App::PropertyFloat", "TransactionalDynamic"), nullptr);
    document()->commitTransaction();
    const auto structureAfterEdit = revisions().current(structureKey);
    const auto wildcardAfterEdit = wildcardRevision();
    EXPECT_GT(structureAfterEdit, structureBeforeEdit);
    EXPECT_EQ(wildcardAfterEdit, wildcardBeforeEdit);
    EXPECT_EQ(revisions().validate(preparedBeforeEdit).size(), 1U);

    const auto preparedBeforeUndo = revisions().capture({structureKey, wildcardKey()});
    ASSERT_TRUE(document()->undo());
    const auto structureAfterUndo = revisions().current(structureKey);
    const auto wildcardAfterUndo = wildcardRevision();
    EXPECT_GT(structureAfterUndo, structureAfterEdit);
    EXPECT_EQ(wildcardAfterUndo, wildcardAfterEdit);
    EXPECT_EQ(object->getPropertyByName("TransactionalDynamic"), nullptr);
    EXPECT_EQ(revisions().validate(preparedBeforeUndo).size(), 1U);

    const auto preparedBeforeRedo = revisions().capture({structureKey, wildcardKey()});
    ASSERT_TRUE(document()->redo());
    const auto structureAfterRedo = revisions().current(structureKey);
    const auto wildcardAfterRedo = wildcardRevision();
    EXPECT_GT(structureAfterRedo, structureAfterUndo);
    EXPECT_EQ(wildcardAfterRedo, wildcardAfterUndo);
    ASSERT_NE(object->getPropertyByName("TransactionalDynamic"), nullptr);
    EXPECT_EQ(revisions().validate(preparedBeforeRedo).size(), 1U);

    const auto preparedBeforeAbort = revisions().capture({structureKey, wildcardKey()});
    document()->openTransaction("dynamic schema abort");
    ASSERT_TRUE(object->removeDynamicProperty("TransactionalDynamic"));
    const auto structureDuringAbort = revisions().current(structureKey);
    const auto wildcardDuringAbort = wildcardRevision();
    EXPECT_GT(structureDuringAbort, structureAfterRedo);
    EXPECT_EQ(wildcardDuringAbort, wildcardAfterRedo);
    document()->abortTransaction();
    const auto structureAfterAbort = revisions().current(structureKey);
    const auto wildcardAfterAbort = wildcardRevision();
    EXPECT_GT(structureAfterAbort, structureDuringAbort);
    EXPECT_EQ(wildcardAfterAbort, wildcardDuringAbort);
    EXPECT_NE(object->getPropertyByName("TransactionalDynamic"), nullptr);
    EXPECT_EQ(revisions().validate(preparedBeforeAbort).size(), 1U);

    EXPECT_GT(revisions().current(modelKey), modelBefore)
        << "undo/redo/abort may classify recompute-admission status as object model state";
    EXPECT_EQ(revisions().current(documentStructureKey), documentStructureBefore);
}

TEST_F(DocumentCollaborationBoundaryTest, unchangedSaveDoesNotStaleModelOrStructureDependencies)
{
    auto* object = document()->addObject("App::FeatureTest", "SaveIngress");
    ASSERT_NE(object, nullptr);

    ScopedTemporaryDirectory temporary("fc_collaboration_boundary_");
    const auto firstPath = (temporary.path / "first.FCStd").string();
    const auto secondPath = (temporary.path / "second.FCStd").string();

    ASSERT_TRUE(document()->saveAs(firstPath.c_str()));

    const auto beforeSaveAs = revisions().capture(dependencyKeysFor(*object));
    ASSERT_TRUE(document()->saveAs(secondPath.c_str()));
    EXPECT_TRUE(revisions().validate(beforeSaveAs).empty())
        << "save-as bookkeeping must not stale model dependencies";

    const auto beforeSave = revisions().capture(dependencyKeysFor(*object));
    ASSERT_TRUE(document()->save());
    EXPECT_TRUE(revisions().validate(beforeSave).empty())
        << "unchanged save must not stale model dependencies";
}

TEST_F(DocumentCollaborationBoundaryTest, structuredSaveSkipsAnUnchangedCanonicalFile)
{
    ASSERT_NE(document()->addObject("App::FeatureTest", "SaveState"), nullptr);
    ScopedTemporaryDirectory temporary("fc_change_aware_save_");
    const auto path = (temporary.path / "state.FCStd").string();

    const auto first = document()->saveAsWithOutcome(path.c_str());
    ASSERT_EQ(first.disposition, App::DocumentSaveDisposition::Written);
    ASSERT_TRUE(first.fileWritten);
    ASSERT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);
    const auto bytesBefore = readTextFile(path);
    const auto timestampBefore = std::filesystem::last_write_time(path);
    const std::string modifiedBefore = document()->LastModifiedDate.getStrValue();

    int starts = 0;
    int finishes = 0;
    auto startConnection = document()->signalStartSave.connect(
        [&](const App::Document&, const std::string&) { ++starts; });
    auto finishConnection = document()->signalFinishSave.connect(
        [&](const App::Document&, const std::string&) { ++finishes; });
    const auto unchanged = document()->saveWithOutcome();
    startConnection.disconnect();
    finishConnection.disconnect();

    EXPECT_EQ(unchanged.disposition, App::DocumentSaveDisposition::Unchanged);
    EXPECT_FALSE(unchanged.fileWritten);
    EXPECT_TRUE(unchanged.succeeded());
    EXPECT_EQ(starts, 0);
    EXPECT_EQ(finishes, 0);
    EXPECT_EQ(readTextFile(path), bytesBefore);
    EXPECT_EQ(std::filesystem::last_write_time(path), timestampBefore);
    EXPECT_EQ(document()->LastModifiedDate.getStrValue(), modifiedBefore);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest,
       abortingATransactionThatRecomputedRestoresTheCleanFileState)
{
    auto* object = document()->addObject<App::FeatureTest>("NestedRecomputeSavepoint");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_nested_recompute_savepoint_");
    const auto path = (temporary.path / "nested-recompute.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);

    document()->openTransaction("edit then recompute");
    object->Label.setValue("dirty before recompute");
    ASSERT_EQ(document()->getFileChangeState(), App::DocumentFileState::Modified);

    // The recompute below commits through a nested transaction inside this
    // still-open caller transaction. An empty recompute plan would open no
    // nested transaction and leave the defect unexercised, so the object
    // must actually need recomputing here.
    object->touch();
    ASSERT_GT(document()->recompute(), 0);

    document()->abortTransaction();
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, canonicalSavepointIsBoundToItsFilePath)
{
    ScopedTemporaryDirectory temporary("fc_canonical_path_binding_");
    const auto original = (temporary.path / "original.FCStd").string();
    const auto replacement = (temporary.path / "replacement.FCStd").string();

    ASSERT_EQ(document()->saveAsWithOutcome(original.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    {
        std::ofstream occupied(replacement, std::ios::binary);
        occupied << "pre-existing destination";
    }

    int fileStateSignals = 0;
    auto stateConnection = document()->signalFileChangeStateChanged().connect(
        [&](const App::Document&) { ++fileStateSignals; });
    document()->FileName.setValue(replacement);
    EXPECT_GT(fileStateSignals, 0);
    ASSERT_TRUE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Modified);

    const auto outcome = document()->saveWithOutcome();
    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);
    EXPECT_GT(std::filesystem::file_size(replacement),
              std::string_view("pre-existing destination").size());
}

TEST_F(DocumentCollaborationBoundaryTest, missingCanonicalFileAndForceSaveAlwaysWrite)
{
    ASSERT_NE(document()->addObject("App::FeatureTest", "MissingCanonical"), nullptr);
    ScopedTemporaryDirectory temporary("fc_missing_canonical_");
    const auto path = (temporary.path / "missing.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_TRUE(std::filesystem::remove(path));

    const auto recreated = document()->saveWithOutcome();
    EXPECT_EQ(recreated.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(recreated.fileWritten);
    EXPECT_TRUE(std::filesystem::exists(path));

    const auto forced = document()->forceSave();
    EXPECT_EQ(forced.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(forced.fileWritten);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, saveCopyNeverMovesTheCanonicalSavepoint)
{
    auto* object = document()->addObject("App::FeatureTest", "CopyState");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_save_copy_state_");
    const auto canonical = (temporary.path / "canonical.FCStd").string();
    const auto copy = (temporary.path / "copy.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(canonical.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    object->Label.setValue("Dirty copy content");
    ASSERT_TRUE(document()->hasPendingFileChanges());
    const auto outcome = document()->saveCopyWithOutcome(copy.c_str());

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::CopyWritten);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_EQ(document()->FileName.getStrValue(), canonical);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(std::filesystem::exists(copy));
    EXPECT_FALSE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest, saveCopyRejectsEveryCanonicalPathAliasBeforeWriting)
{
    auto* object = document()->addObject("App::FeatureTest", "CopyAliasState");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_save_copy_alias_");
    const auto canonical = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(canonical.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    object->Label.setValue("Pending changes must survive rejected aliases");
    ASSERT_TRUE(document()->hasPendingFileChanges());
    const auto pendingBefore = document()->getPendingFileChanges().toUnderlyingType();
    const auto bytesBefore = readTextFile(canonical);
    const auto timestampBefore = std::filesystem::last_write_time(canonical);
    const std::string fileNameBefore = document()->FileName.getStrValue();
    const std::string modifiedDateBefore = document()->LastModifiedDate.getStrValue();
    int starts = 0;
    int finishes = 0;
    int documentSerializations = 0;
    int globalSerializations = 0;
    auto startConnection = document()->signalStartSave.connect(
        [&](const App::Document&, const std::string&) { ++starts; });
    auto finishConnection = document()->signalFinishSave.connect(
        [&](const App::Document&, const std::string&) { ++finishes; });
    auto documentSaveConnection = document()->signalSaveDocument.connect(
        [&](Base::Writer&) { ++documentSerializations; });
    auto globalSaveConnection = App::GetApplication().signalSaveDocument.connect(
        [&](const App::Document& saved) {
            if (&saved == document()) {
                ++globalSerializations;
            }
        });

    const auto expectRejectedAlias = [&](const std::filesystem::path& alias) {
        const auto outcome = document()->saveCopyWithOutcome(alias.string().c_str());
        EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed) << alias;
        EXPECT_FALSE(outcome.fileWritten) << alias;
        EXPECT_EQ(outcome.errorCode, "COPY_TARGET_IS_CANONICAL") << alias;
        EXPECT_EQ(starts, 0) << alias;
        EXPECT_EQ(finishes, 0) << alias;
        EXPECT_EQ(documentSerializations, 0) << alias;
        EXPECT_EQ(globalSerializations, 0) << alias;
        EXPECT_EQ(document()->FileName.getStrValue(), fileNameBefore) << alias;
        EXPECT_EQ(document()->LastModifiedDate.getStrValue(), modifiedDateBefore) << alias;
        EXPECT_EQ(document()->getPendingFileChanges().toUnderlyingType(), pendingBefore)
            << alias;
        EXPECT_TRUE(document()->hasPendingFileChanges()) << alias;
        EXPECT_FALSE(document()->lastCanonicalSaveFailed()) << alias;
        EXPECT_EQ(readTextFile(canonical), bytesBefore) << alias;
        EXPECT_EQ(std::filesystem::last_write_time(canonical), timestampBefore) << alias;
    };

    expectRejectedAlias(canonical);
    expectRejectedAlias(temporary.path / "." / "canonical.FCStd");

    std::error_code relativeError;
    const auto relativeAlias = std::filesystem::relative(
        canonical, std::filesystem::current_path(), relativeError);
    if (!relativeError) {
        expectRejectedAlias(relativeAlias);
    }

    const auto symlinkAlias = temporary.path / "canonical-symlink.FCStd";
    std::error_code symlinkError;
    std::filesystem::create_symlink(canonical, symlinkAlias, symlinkError);
    if (!symlinkError) {
        expectRejectedAlias(symlinkAlias);
    }

    const auto hardlinkAlias = temporary.path / "canonical-hardlink.FCStd";
    std::error_code hardlinkError;
    std::filesystem::create_hard_link(canonical, hardlinkAlias, hardlinkError);
    if (!hardlinkError) {
        expectRejectedAlias(hardlinkAlias);
    }

#ifdef FC_OS_WIN32
    expectRejectedAlias(temporary.path / "CANONICAL.FCSTD");
#endif

    startConnection.disconnect();
    finishConnection.disconnect();
    documentSaveConnection.disconnect();
    globalSaveConnection.disconnect();
}

TEST_F(DocumentCollaborationBoundaryTest, saveCopyDoesNotDirtyDocumentsLinkedToTheCanonicalSource)
{
    ScopedTemporaryDirectory temporary("fc_save_copy_xlink_");
    ScopedApplicationDocument sourceScope("copySource");
    auto* source = sourceScope.document;
    ASSERT_NE(source, nullptr);
    auto* sourceObject = source->addObject("App::FeatureTest", "SourceObject");
    ASSERT_NE(sourceObject, nullptr);
    const auto sourcePath = temporary.path / "source.FCStd";
    ASSERT_EQ(source->saveAsWithOutcome(sourcePath.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto* dependentObject = document()->addObject("App::FeatureTest", "DependentObject");
    ASSERT_NE(dependentObject, nullptr);
    const auto dependentPath = temporary.path / "dependent.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(dependentPath.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        dependentObject->addDynamicProperty("App::PropertyXLink", "ExternalSource"));
    ASSERT_NE(link, nullptr);
    link->setValue(sourceObject);
    ASSERT_EQ(document()->forceSave().disposition, App::DocumentSaveDisposition::Written);
    ASSERT_FALSE(document()->hasPendingFileChanges());

    sourceObject->Label.setValue("Dirty content for a noncanonical copy");
    ASSERT_TRUE(source->hasPendingFileChanges());
    int dependentStateSignals = 0;
    auto stateConnection = document()->signalFileChangeStateChanged().connect(
        [&](const App::Document&) { ++dependentStateSignals; });
    const auto copyPath = temporary.path / "source-copy.FCStd";
    const auto copyOutcome = source->saveCopyWithOutcome(copyPath.string().c_str());

    ASSERT_EQ(copyOutcome.disposition, App::DocumentSaveDisposition::CopyWritten);
    EXPECT_TRUE(copyOutcome.fileWritten);
    EXPECT_TRUE(std::filesystem::exists(copyPath));
    EXPECT_TRUE(source->hasPendingFileChanges());
    EXPECT_EQ(source->getActiveSaveIntent(), App::DocumentSaveIntent::Canonical);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);
    EXPECT_EQ(dependentStateSignals, 0);

    // Canonical writes still notify linked documents about the source
    // timestamp change; only noncanonical output is filtered.
    ASSERT_EQ(source->forceSave().disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_GT(dependentStateSignals, 0);
    stateConnection.disconnect();
}

TEST_F(DocumentCollaborationBoundaryTest,
       legacyBackupPolicyDisabledStillUsesAtomicRetainedHandleSerialization)
{
    auto* object = document()->addObject("App::FeatureTest", "AtomicWithoutBackups");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_atomic_without_backup_policy_");
    const auto path = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto bytesBefore = readTextFile(path);
    object->Label.setValue("Dirty bytes that must not reach the destination");

    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    ScopedBoolPreference disableLegacyPolicy(preferences, "BackupPolicy", false);
    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::SerializationSync;
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->forceSave();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "SERIALIZATION_IO_FAILED");
    EXPECT_EQ(readTextFile(path), bytesBefore);
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest,
       saveAsNoReplaceRejectsDestinationCreatedAfterSerialization)
{
    ScopedTemporaryDirectory temporary("fc_save_as_late_no_replace_");
    const auto original = temporary.path / "original.FCStd";
    const auto destination = temporary.path / "late.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const std::string originalIdentity = document()->FileName.getStrValue();

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [&](App::Internal::DocumentFileReplacementRequest& request) {
            request.beforeFinalBoundaryValidation = [&] {
                std::ofstream conflict(destination, std::ios::binary);
                conflict << "late conflicting bytes";
            };
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->saveAsWithOutcome(destination.string().c_str(), false);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "DESTINATION_EXISTS");
    EXPECT_EQ(readTextFile(destination), "late conflicting bytes");
    EXPECT_EQ(document()->FileName.getStrValue(), originalIdentity);
}

TEST_F(DocumentCollaborationBoundaryTest, canonicalSaveRejectsExternallyChangedFile)
{
    auto* object = document()->addObject("App::FeatureTest", "ExternalChange");
    ASSERT_NE(object, nullptr);
    object->Label.setValue("Original content");
    ScopedTemporaryDirectory temporary("fc_external_change_save_");
    const auto path = temporary.path / "changed.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto originalBytes = readTextFile(path);
    {
        std::ofstream external(path, std::ios::binary | std::ios::trunc);
        external << "newer content written by another program";
    }
    const auto newerBytes = readTextFile(path);
    ASSERT_NE(newerBytes, originalBytes);

    object->Label.setValue("Pending user edit");
    ASSERT_TRUE(document()->hasPendingFileChanges());

    const auto outcome = document()->saveWithOutcome();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "DESTINATION_CHANGED");
    EXPECT_NE(outcome.message.find("changed on disk"), std::string::npos)
        << outcome.message;
    EXPECT_EQ(readTextFile(path), newerBytes);
    EXPECT_EQ(document()->FileName.getStrValue(), path.string());
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());

    // Force Save is the explicit override and updates the guard to the bytes it wrote.
    const auto forced = document()->forceSave();
    EXPECT_EQ(forced.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(forced.fileWritten);
    EXPECT_NE(readTextFile(path), newerBytes);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, reopenedDocumentRejectsExternalReplacement)
{
    ScopedTemporaryDirectory temporary("fc_reopened_external_change_");
    const auto path = temporary.path / "opened.FCStd";
    const auto newerPath = temporary.path / "newer.FCStd";
    {
        ScopedApplicationDocument original("fc_external_original");
        auto* box = original.document->addObject("App::FeatureTest", "Box");
        ASSERT_NE(box, nullptr);
        static_cast<App::FeatureTest*>(box)->Integer.setValue(10);
        ASSERT_EQ(original.document->saveAsWithOutcome(path.string().c_str()).disposition,
                  App::DocumentSaveDisposition::Written);
        ASSERT_TRUE(App::GetApplication().closeDocument(original.name.c_str()));
        original.document = nullptr;
    }
    {
        ScopedApplicationDocument newer("fc_external_newer");
        auto* box = newer.document->addObject("App::FeatureTest", "Box");
        ASSERT_NE(box, nullptr);
        static_cast<App::FeatureTest*>(box)->Integer.setValue(99);
        ASSERT_EQ(newer.document->saveAsWithOutcome(newerPath.string().c_str()).disposition,
                  App::DocumentSaveDisposition::Written);
        ASSERT_TRUE(App::GetApplication().closeDocument(newer.name.c_str()));
        newer.document = nullptr;
    }

    auto* reopened = App::GetApplication().openDocument(path.string().c_str());
    ASSERT_NE(reopened, nullptr);
    const auto closeReopened = qScopeGuard([&] {
        if (App::GetApplication().getDocument(reopened->getName())) {
            App::GetApplication().closeDocument(reopened->getName());
        }
    });
    auto* box = reopened->getObject("Box");
    ASSERT_NE(box, nullptr);
    auto* feature = dynamic_cast<App::FeatureTest*>(box);
    ASSERT_NE(feature, nullptr);
    ASSERT_EQ(feature->Integer.getValue(), 10);

    std::filesystem::copy_file(newerPath,
                               path,
                               std::filesystem::copy_options::overwrite_existing);
    const auto newerBytes = readTextFile(path);
    feature->Integer.setValue(11);
    ASSERT_TRUE(reopened->hasPendingFileChanges());

    const auto outcome = reopened->saveWithOutcome();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_EQ(outcome.errorCode, "DESTINATION_CHANGED");
    EXPECT_NE(outcome.message.find("changed on disk"), std::string::npos)
        << outcome.message;
    EXPECT_EQ(readTextFile(path), newerBytes);
    EXPECT_TRUE(reopened->hasPendingFileChanges());
    EXPECT_TRUE(reopened->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       canonicalSaveFailsClosedWhenGuardPrimitiveUnavailable)
{
    auto* object = document()->addObject("App::FeatureTest", "GuardUnavailable");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_guard_unavailable_");
    const auto path = temporary.path / "guard.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto bytesBefore = readTextFile(path);
    object->Label.setValue("Pending edit that must not overwrite");

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::CompareAndSwapAuthorityUnavailable;
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->saveWithOutcome();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_EQ(outcome.errorCode, "COMPARE_AND_SWAP_AUTHORITY_UNAVAILABLE");
    EXPECT_EQ(readTextFile(path), bytesBefore);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       canonicalSaveFailureAfterVerifiedWriteTracksInstalledBytes)
{
    auto* object = document()->addObject("App::FeatureTest", "VerifiedWriteFailure");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_save_failure_tracking_");
    const auto path = temporary.path / "tracking.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    object->Label.setValue("First pending edit");

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault = App::Internal::DocumentFileWriterTestFault::BeforeDurabilityFlush;
        });
    ASSERT_TRUE(decorator);

    const auto failed = document()->saveWithOutcome();
    decorator.reset();

    EXPECT_EQ(failed.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_TRUE(failed.fileWritten);
    EXPECT_FALSE(failed.durabilityVerified);
    EXPECT_EQ(failed.errorCode, "TEST_INJECTED_DURABILITY_FAILURE");
    EXPECT_TRUE(document()->hasPendingFileChanges());

    object->Label.setValue("Second pending edit");
    const auto retried = document()->saveWithOutcome();

    EXPECT_EQ(retried.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(retried.fileWritten);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, saveAsCompareAndSwapAcceptsMatchingSha256)
{
    auto* object = document()->addObject("App::FeatureTest", "MatchingCas");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_save_as_matching_cas_");
    const auto original = temporary.path / "original.FCStd";
    const auto destination = temporary.path / "external.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    {
        std::ofstream external(destination, std::ios::binary);
        external << "expected external bytes";
    }
    const auto expectedHash = sha256File(destination);
    object->Label.setValue("Serialized CAS content");

    const auto outcome = document()->saveAsWithOutcome(
        destination.string().c_str(), true, expectedHash);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_TRUE(outcome.errorCode.empty());
    EXPECT_EQ(document()->FileName.getStrValue(), destination.string());
    EXPECT_NE(readTextFile(destination), "expected external bytes");
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, saveAsCompareAndSwapRejectsMismatchingSha256)
{
    ScopedTemporaryDirectory temporary("fc_save_as_mismatching_cas_");
    const auto original = temporary.path / "original.FCStd";
    const auto destination = temporary.path / "external.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    {
        std::ofstream external(destination, std::ios::binary);
        external << "externally changed bytes";
    }
    const auto bytesBefore = readTextFile(destination);
    const std::string originalIdentity = document()->FileName.getStrValue();

    const auto outcome = document()->saveAsWithOutcome(
        destination.string().c_str(), true, std::string(64, '0'));

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "DESTINATION_CHANGED");
    EXPECT_EQ(readTextFile(destination), bytesBefore);
    EXPECT_EQ(document()->FileName.getStrValue(), originalIdentity);
}

TEST_F(DocumentCollaborationBoundaryTest,
       saveAsExpectedHashWithoutOverwriteUsesCanonicalFailureOverlay)
{
    ScopedTemporaryDirectory temporary("fc_save_as_hash_policy_overlay_");
    const auto original = temporary.path / "original.FCStd";
    const auto attempted = temporary.path / "attempted.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_FALSE(document()->lastCanonicalSaveFailed());

    int stateNotifications = 0;
    int outcomeNotifications = 0;
    auto stateConnection = document()->signalFileChangeStateChanged().connect(
        [&](const App::Document&) { ++stateNotifications; });
    auto outcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) {
            ++outcomeNotifications;
        });

    const auto outcome = document()->saveAsWithOutcome(
        attempted.string().c_str(), false, std::string(64, 'a'));
    outcomeConnection.disconnect();
    stateConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "EXPECTED_DESTINATION_REQUIRES_OVERWRITE");
    EXPECT_TRUE(outcome.lastCanonicalSaveFailed);
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
    EXPECT_EQ(stateNotifications, 1);
    EXPECT_EQ(outcomeNotifications, 1);
    EXPECT_EQ(document()->FileName.getStrValue(), original.string());
    EXPECT_FALSE(std::filesystem::exists(attempted));
}

TEST_F(DocumentCollaborationBoundaryTest,
       saveCopyRejectsCanonicalHardlinkInstalledAtFinalBoundary)
{
    auto* object = document()->addObject("App::FeatureTest", "CopyBoundaryAlias");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_save_copy_boundary_alias_");
    const auto canonical = temporary.path / "canonical.FCStd";
    const auto destination = temporary.path / "copy.FCStd";
    const auto probe = temporary.path / "hardlink-probe";
    ASSERT_EQ(document()->saveAsWithOutcome(canonical.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    std::error_code linkError;
    std::filesystem::create_hard_link(canonical, probe, linkError);
    if (linkError) {
        GTEST_SKIP() << "hard-link creation is unavailable: " << linkError.message();
    }
    ASSERT_TRUE(std::filesystem::remove(probe));
    object->Label.setValue("Dirty content must not replace the canonical alias");
    const auto canonicalBytes = readTextFile(canonical);

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [&](App::Internal::DocumentFileReplacementRequest& request) {
            request.beforeFinalBoundaryValidation = [&] {
                linkError.clear();
                std::filesystem::create_hard_link(canonical, destination, linkError);
            };
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->saveCopyWithOutcome(destination.string().c_str());

    ASSERT_FALSE(linkError) << linkError.message();
    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_EQ(outcome.errorCode, "DESTINATION_ALIASES_FORBIDDEN_FILE");
    EXPECT_EQ(readTextFile(canonical), canonicalBytes);
    EXPECT_EQ(readTextFile(destination), canonicalBytes);
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest,
       postInstallDurabilityFailureReportsWrittenWithoutAdoptingSaveAsIdentity)
{
    ScopedTemporaryDirectory temporary("fc_save_as_durability_failure_");
    const auto original = temporary.path / "original.FCStd";
    const auto attempted = temporary.path / "attempted.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const std::string originalIdentity = document()->FileName.getStrValue();
    int fileNameNotifications = 0;
    int labelNotifications = 0;
    auto changeConnection = document()->signalChanged.connect(
        [&](const App::Document& changed, const App::Property& property) {
            fileNameNotifications += &property == &changed.FileName ? 1 : 0;
            labelNotifications += &property == &changed.Label ? 1 : 0;
        });
    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::BeforeDurabilityFlush;
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->saveAsWithOutcome(attempted.string().c_str(), true);
    changeConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "TEST_INJECTED_DURABILITY_FAILURE");
    EXPECT_TRUE(std::filesystem::exists(attempted));
    EXPECT_EQ(document()->FileName.getStrValue(), originalIdentity);
    EXPECT_EQ(fileNameNotifications, 0);
    EXPECT_EQ(labelNotifications, 0);
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       failedWrittenRecoveryWarningAllocationCannotEraseTruthOrEvidence)
{
    auto* object = document()->addObject("App::FeatureTest", "FailedWrittenRecovery");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_failed_written_recovery_");
    const auto canonical = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(canonical.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto previousBytes = readTextFile(canonical);
    object->Label.setValue("Installed bytes whose durability proof will fail");

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::BeforeDurabilityFlush;
        });
    ASSERT_TRUE(decorator);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(
        [](const App::Internal::DocumentPostDurableSaveCheckpoint checkpoint) {
            if (checkpoint
                == App::Internal::DocumentPostDurableSaveCheckpoint::
                    BeforeFailedReplacementRecoveryWarning) {
                throw std::bad_alloc();
            }
        });

    const auto outcome = document()->forceSave();
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "TEST_INJECTED_DURABILITY_FAILURE");
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
    bool previousBytesRetained = false;
    for (const auto& entry : std::filesystem::directory_iterator(temporary.path)) {
        if (entry.path() != canonical && std::filesystem::is_regular_file(entry.path())
            && readTextFile(entry.path()) == previousBytes) {
            previousBytesRetained = true;
            break;
        }
    }
    EXPECT_TRUE(previousBytesRetained)
        << "the exact previous canonical bytes must remain named recovery evidence";
}

TEST_F(DocumentCollaborationBoundaryTest,
       failedReplacementOutcomePromotionFaultPreservesWrittenTruth)
{
    auto* object = document()->addObject("App::FeatureTest", "FailedOutcomePromotion");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_failed_outcome_promotion_");
    const auto canonical = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(canonical.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    object->Label.setValue("Installed bytes with an unverified durability boundary");

    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::BeforeDurabilityFlush;
        });
    ASSERT_TRUE(decorator);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(
        [](const App::Internal::DocumentPostDurableSaveCheckpoint checkpoint) {
            if (checkpoint
                == App::Internal::DocumentPostDurableSaveCheckpoint::
                    BeforeFailedReplacementOutcomePromotion) {
                throw std::bad_alloc();
            }
        });

    bool observerRan = false;
    bool observerFileWritten = false;
    std::string observerError;
    auto outcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome& observed) {
            observerRan = true;
            observerFileWritten = observed.fileWritten;
            observerError = observed.errorCode;
        });
    const auto outcome = document()->forceSave();
    outcomeConnection.disconnect();
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_FALSE(outcome.durabilityVerified);
    EXPECT_EQ(outcome.errorCode, "TEST_INJECTED_DURABILITY_FAILURE");
    EXPECT_TRUE(observerRan);
    EXPECT_TRUE(observerFileWritten);
    EXPECT_EQ(observerError, outcome.errorCode);
    EXPECT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       backupMaintenanceFailureIsAWarningAfterDurableCanonicalWrite)
{
    auto* object = document()->addObject("App::FeatureTest", "BackupWarning");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_backup_warning_outcome_");
    const auto path = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto bytesBefore = readTextFile(path);
    object->Label.setValue("New durable content despite backup warning");

    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    ScopedBoolPreference enablePolicy(preferences, "BackupPolicy", true);
    ScopedBoolPreference enableBackups(preferences, "CreateBackupFiles", true);
    ScopedIntPreference retainOne(preferences, "CountBackupFiles", 1);
    App::Internal::setBackupPolicyBeforeInstallHookForTesting(
        [](const std::string&) { throw std::runtime_error("injected backup failure"); });

    const auto outcome = document()->saveWithOutcome();
    App::Internal::setBackupPolicyBeforeInstallHookForTesting({});

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_TRUE(outcome.errorCode.empty());
    EXPECT_FALSE(outcome.warnings.empty());
    EXPECT_NE(readTextFile(path), bytesBefore);
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest,
       postCommitAllocationFaultCannotReclassifyDurableCanonicalWrite)
{
    auto* object = document()->addObject("App::FeatureTest", "PostCommitAllocationFault");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_post_commit_allocation_fault_");
    const auto path = temporary.path / "canonical.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto bytesBefore = readTextFile(path);
    object->Label.setValue("Durable bytes despite allocation fault");

    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(
        [](const App::Internal::DocumentPostDurableSaveCheckpoint checkpoint) {
            if (checkpoint
                == App::Internal::DocumentPostDurableSaveCheckpoint::BeforeBackupMaintenance) {
                throw std::bad_alloc();
            }
        });
    const auto outcome = document()->forceSave();
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_TRUE(outcome.errorCode.empty());
    EXPECT_FALSE(outcome.warnings.empty());
    EXPECT_NE(readTextFile(path), bytesBefore);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_FALSE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       postCommitProgrammingFaultCannotRollbackDurableSaveAsIdentity)
{
    auto* object = document()->addObject("App::FeatureTest", "PostCommitProgrammingFault");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_post_commit_programming_fault_");
    const auto original = temporary.path / "original.FCStd";
    const auto attempted = temporary.path / "adopted.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    object->Label.setValue("Durable Save As bytes despite programming fault");

    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(
        [](const App::Internal::DocumentPostDurableSaveCheckpoint checkpoint) {
            if (checkpoint
                == App::Internal::DocumentPostDurableSaveCheckpoint::BeforeProgramVersionUpdate) {
                throw std::logic_error("injected post-commit programming fault");
            }
        });
    const auto outcome = document()->saveAsWithOutcome(attempted.string().c_str(), true);
    App::Internal::setDocumentPostDurableSaveCheckpointHookForTesting(nullptr);

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_TRUE(outcome.errorCode.empty());
    EXPECT_FALSE(outcome.warnings.empty());
    EXPECT_EQ(outcome.canonicalPath, attempted.string());
    EXPECT_EQ(document()->FileName.getStrValue(), attempted.string());
    EXPECT_EQ(document()->Label.getStrValue(), "adopted");
    EXPECT_TRUE(std::filesystem::exists(attempted));
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_FALSE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       failedSaveAsEmitsNoProvisionalIdentityOrMetadataPropertyEvents)
{
    ScopedTemporaryDirectory temporary("fc_failed_save_as_notification_boundary_");
    const auto original = temporary.path / "first" / "original.FCStd";
    const auto attempted = temporary.path / "second" / "attempted.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    auto* tip = document()->addObject("App::FeatureTest", "PendingTip");
    ASSERT_NE(tip, nullptr);
    document()->Tip.setValue(tip);
    document()->LastModifiedDate.setValue("2000-01-01T00:00:00Z");
    document()->LastModifiedBy.setValue("Provisional author baseline");
    const std::string originalFileName = document()->FileName.getStrValue();
    const std::string originalLabel = document()->Label.getStrValue();
    const std::string originalUid = document()->Uid.getValueStr();
    const std::string originalTransientDir = document()->TransientDir.getStrValue();
    const std::string originalTipName = document()->TipName.getStrValue();
    const std::string originalModifiedDate = document()->LastModifiedDate.getStrValue();
    const std::string originalModifiedBy = document()->LastModifiedBy.getStrValue();

    int beforeEvents = 0;
    int changedEvents = 0;
    int propertyChangedEvents = 0;
    int globalRelabelNotifications = 0;
    std::vector<std::string> cachedPaths;
    auto beforeConnection = document()->signalBeforeChange.connect(
        [&](const App::Document& changed, const App::Property&) {
            ++beforeEvents;
            cachedPaths.push_back(changed.FileName.getStrValue());
        });
    auto changeConnection = document()->signalChanged.connect(
        [&](const App::Document& changed, const App::Property&) {
            ++changedEvents;
            cachedPaths.push_back(changed.FileName.getStrValue());
        });
    auto relabelConnection = App::GetApplication().signalRelabelDocument.connect(
        [&](const App::Document& changed) {
            if (&changed == document()) {
                ++globalRelabelNotifications;
            }
        });
    const auto cachePropertyChange = [&](const App::Property&) {
        ++propertyChangedEvents;
        cachedPaths.push_back(document()->FileName.getStrValue());
    };
    auto fileNamePropertyConnection =
        document()->FileName.signalChanged.connect(cachePropertyChange);
    auto labelPropertyConnection = document()->Label.signalChanged.connect(cachePropertyChange);
    auto uidPropertyConnection = document()->Uid.signalChanged.connect(cachePropertyChange);
    auto transientDirPropertyConnection =
        document()->TransientDir.signalChanged.connect(cachePropertyChange);
    auto tipNamePropertyConnection =
        document()->TipName.signalChanged.connect(cachePropertyChange);
    auto modifiedDatePropertyConnection =
        document()->LastModifiedDate.signalChanged.connect(cachePropertyChange);
    auto modifiedByPropertyConnection =
        document()->LastModifiedBy.signalChanged.connect(cachePropertyChange);
    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::SerializationSync;
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->saveAsWithOutcome(attempted.string().c_str(), true);
    modifiedByPropertyConnection.disconnect();
    modifiedDatePropertyConnection.disconnect();
    tipNamePropertyConnection.disconnect();
    transientDirPropertyConnection.disconnect();
    uidPropertyConnection.disconnect();
    labelPropertyConnection.disconnect();
    fileNamePropertyConnection.disconnect();
    beforeConnection.disconnect();
    changeConnection.disconnect();
    relabelConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(outcome.errorCode, "SERIALIZATION_IO_FAILED");
    EXPECT_EQ(beforeEvents, 0);
    EXPECT_EQ(changedEvents, 0);
    EXPECT_EQ(propertyChangedEvents, 0);
    EXPECT_EQ(globalRelabelNotifications, 0);
    EXPECT_TRUE(cachedPaths.empty());
    EXPECT_EQ(document()->FileName.getStrValue(), originalFileName);
    EXPECT_EQ(document()->Label.getStrValue(), originalLabel);
    EXPECT_EQ(document()->Uid.getValueStr(), originalUid);
    EXPECT_EQ(document()->TransientDir.getStrValue(), originalTransientDir);
    EXPECT_EQ(document()->TipName.getStrValue(), originalTipName);
    EXPECT_EQ(document()->LastModifiedDate.getStrValue(), originalModifiedDate);
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(), originalModifiedBy);
    EXPECT_FALSE(std::filesystem::exists(attempted));
}

TEST_F(DocumentCollaborationBoundaryTest,
       durableSaveAsReplaysAdoptionInOrderAfterCleanSavepointAndBeforeOutcome)
{
    ScopedTemporaryDirectory temporary("fc_successful_save_as_notification_boundary_");
    const auto original = temporary.path / "first" / "original.FCStd";
    const auto attempted = temporary.path / "second" / "adopted.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    auto* tip = document()->addObject("App::FeatureTest", "CommittedTip");
    ASSERT_NE(tip, nullptr);
    document()->Tip.setValue(tip);
    document()->LastModifiedDate.setValue("2000-01-01T00:00:00Z");
    document()->LastModifiedBy.setValue("Author before Save As");

    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    ScopedBoolPreference setAuthorOnSave(preferences, "prefSetAuthorOnSave", true);
    ScopedAsciiPreference savedAuthor(preferences, "prefAuthor", "Committed Save As Author");

    std::vector<std::string> events;
    bool everyReplaySawCleanSavepoint = true;
    bool everyReplaySawInstalledTarget = true;
    const auto noteReplayBoundary = [&] {
        everyReplaySawCleanSavepoint = everyReplaySawCleanSavepoint
            && document()->getFileChangeState() == App::DocumentFileState::Clean
            && !document()->hasPendingFileChanges()
            && !document()->lastCanonicalSaveFailed();
        everyReplaySawInstalledTarget = everyReplaySawInstalledTarget
            && std::filesystem::exists(attempted);
    };
    auto changeConnection = document()->signalChanged.connect(
        [&](const App::Document& changed, const App::Property& property) {
            if (&property == &changed.FileName) {
                events.emplace_back("DocumentFileName");
            }
            else if (&property == &changed.Label) {
                events.emplace_back("DocumentLabel");
            }
            else if (&property == &changed.Uid) {
                events.emplace_back("DocumentUid");
            }
            else if (&property == &changed.TransientDir) {
                events.emplace_back("DocumentTransientDir");
            }
            else if (&property == &changed.TipName) {
                events.emplace_back("DocumentTipName");
            }
            else if (&property == &changed.LastModifiedDate) {
                events.emplace_back("DocumentLastModifiedDate");
            }
            else if (&property == &changed.LastModifiedBy) {
                events.emplace_back("DocumentLastModifiedBy");
            }
            else {
                events.emplace_back("UnexpectedDocumentProperty");
            }
            EXPECT_EQ(changed.FileName.getStrValue(), attempted.string());
            noteReplayBoundary();
        });
    auto relabelConnection = App::GetApplication().signalRelabelDocument.connect(
        [&](const App::Document& changed) {
            if (&changed == document()) {
                events.emplace_back("GlobalRelabel");
                noteReplayBoundary();
            }
        });
    const auto connectProperty = [&](App::Property& property, const char* name) {
        return property.signalChanged.connect([&, name](const App::Property&) {
            events.emplace_back(name);
            EXPECT_EQ(document()->FileName.getStrValue(), attempted.string());
            noteReplayBoundary();
        });
    };
    auto fileNamePropertyConnection =
        connectProperty(document()->FileName, "PropertyFileName");
    auto labelPropertyConnection = connectProperty(document()->Label, "PropertyLabel");
    auto uidPropertyConnection = connectProperty(document()->Uid, "PropertyUid");
    auto transientDirPropertyConnection =
        connectProperty(document()->TransientDir, "PropertyTransientDir");
    auto tipNamePropertyConnection =
        connectProperty(document()->TipName, "PropertyTipName");
    auto modifiedDatePropertyConnection =
        connectProperty(document()->LastModifiedDate, "PropertyLastModifiedDate");
    auto modifiedByPropertyConnection =
        connectProperty(document()->LastModifiedBy, "PropertyLastModifiedBy");
    auto outcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document& changed, const App::DocumentSaveOutcome& outcome) {
            if (&changed == document()) {
                events.emplace_back("SaveOutcome");
                EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
                noteReplayBoundary();
            }
        });

    const auto outcome = document()->saveAsWithOutcome(attempted.string().c_str(), true);
    outcomeConnection.disconnect();
    modifiedByPropertyConnection.disconnect();
    modifiedDatePropertyConnection.disconnect();
    tipNamePropertyConnection.disconnect();
    transientDirPropertyConnection.disconnect();
    uidPropertyConnection.disconnect();
    labelPropertyConnection.disconnect();
    fileNamePropertyConnection.disconnect();
    relabelConnection.disconnect();
    changeConnection.disconnect();

    const std::vector<std::string> expected {
        "DocumentFileName",
        "PropertyFileName",
        "DocumentLabel",
        "GlobalRelabel",
        "PropertyLabel",
        "DocumentUid",
        "DocumentTransientDir",
        "PropertyTransientDir",
        "DocumentTipName",
        "PropertyTipName",
        "DocumentLastModifiedDate",
        "PropertyLastModifiedDate",
        "DocumentLastModifiedBy",
        "PropertyLastModifiedBy",
        "SaveOutcome",
    };
    EXPECT_EQ(events, expected);
    EXPECT_TRUE(everyReplaySawCleanSavepoint);
    EXPECT_TRUE(everyReplaySawInstalledTarget);
    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_EQ(document()->FileName.getStrValue(), attempted.string());
    EXPECT_EQ(document()->Label.getStrValue(), "adopted");
    EXPECT_EQ(document()->TipName.getStrValue(), tip->getNameInDocument());
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(), "Committed Save As Author");
    EXPECT_TRUE(std::filesystem::exists(attempted));
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest,
       canonicalMetadataPropertyCallbackRunsAfterSavepointAndRemainsDirty)
{
    auto* object = document()->addObject("App::FeatureTest", "MetadataObserverMutation");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_canonical_metadata_callback_");
    const auto path = temporary.path / "canonical.FCStd";
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    ScopedBoolPreference setAuthorOnSave(preferences, "prefSetAuthorOnSave", true);
    ScopedAsciiPreference savedAuthor(
        preferences, "prefAuthor", "Canonical metadata callback baseline");
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_EQ(document()->LastModifiedBy.getStrValue(),
              "Canonical metadata callback baseline");
    preferences->SetASCII("prefAuthor", "Canonical metadata callback mutation");

    int callbackCount = 0;
    bool callbackSawCleanSavepoint = false;
    bool callbackSawInstalledTarget = false;
    auto metadataConnection = document()->LastModifiedBy.signalChanged.connect(
        [&](const App::Property&) {
            ++callbackCount;
            callbackSawCleanSavepoint = document()->getFileChangeState()
                    == App::DocumentFileState::Clean
                && !document()->hasPendingFileChanges()
                && !document()->lastCanonicalSaveFailed();
            callbackSawInstalledTarget = std::filesystem::exists(path);
            object->Label.setValue("Mutation from canonical metadata property observer");
        });
    const auto before = captureFor(object->getNameInDocument());

    const auto outcome = document()->forceSave();
    metadataConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.durabilityVerified);
    EXPECT_EQ(callbackCount, 1);
    EXPECT_TRUE(callbackSawCleanSavepoint);
    EXPECT_TRUE(callbackSawInstalledTarget);
    EXPECT_STREQ(object->Label.getValue(),
                 "Mutation from canonical metadata property observer");
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(),
              "Canonical metadata callback mutation");
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(
        document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    EXPECT_TRUE(outcome.pendingChanges.testFlag(App::DocumentFileChange::Model));
    expectExactDeltasAndConflicts(
        before, {0, 1, 0, 0, 0}, "canonical metadata property callback");
}

TEST_F(DocumentCollaborationBoundaryTest,
       failedCanonicalWriteEmitsNoProvisionalMetadataPropertyEvents)
{
    ScopedTemporaryDirectory temporary("fc_failed_canonical_metadata_notification_");
    const auto path = temporary.path / "canonical.FCStd";
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    ScopedBoolPreference setAuthorOnSave(preferences, "prefSetAuthorOnSave", true);
    ScopedAsciiPreference savedAuthor(
        preferences, "prefAuthor", "Failed canonical metadata baseline");
    ASSERT_EQ(document()->saveAsWithOutcome(path.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    const auto originalBytes = readTextFile(path);
    const std::string originalTipName = document()->TipName.getStrValue();
    const std::string originalModifiedDate = document()->LastModifiedDate.getStrValue();
    const std::string originalModifiedBy = document()->LastModifiedBy.getStrValue();
    preferences->SetASCII("prefAuthor", "Provisional failed canonical author");

    int beforeEvents = 0;
    int changedEvents = 0;
    int propertyEvents = 0;
    int relabelEvents = 0;
    auto beforeConnection = document()->signalBeforeChange.connect(
        [&](const App::Document&, const App::Property&) { ++beforeEvents; });
    auto changedConnection = document()->signalChanged.connect(
        [&](const App::Document&, const App::Property&) { ++changedEvents; });
    const auto recordProperty = [&](const App::Property&) { ++propertyEvents; };
    auto tipNameConnection = document()->TipName.signalChanged.connect(recordProperty);
    auto modifiedDateConnection =
        document()->LastModifiedDate.signalChanged.connect(recordProperty);
    auto modifiedByConnection =
        document()->LastModifiedBy.signalChanged.connect(recordProperty);
    auto relabelConnection = App::GetApplication().signalRelabelDocument.connect(
        [&](const App::Document& changed) {
            if (&changed == document()) {
                ++relabelEvents;
            }
        });
    auto decorator = App::Internal::setDocumentFileWriterRequestDecoratorForTesting(
        [](App::Internal::DocumentFileReplacementRequest& request) {
            request.testFault =
                App::Internal::DocumentFileWriterTestFault::SerializationSync;
        });
    ASSERT_TRUE(decorator);

    const auto outcome = document()->forceSave();
    relabelConnection.disconnect();
    modifiedByConnection.disconnect();
    modifiedDateConnection.disconnect();
    tipNameConnection.disconnect();
    changedConnection.disconnect();
    beforeConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(outcome.errorCode, "SERIALIZATION_IO_FAILED");
    EXPECT_EQ(beforeEvents, 0);
    EXPECT_EQ(changedEvents, 0);
    EXPECT_EQ(propertyEvents, 0);
    EXPECT_EQ(relabelEvents, 0);
    EXPECT_EQ(document()->TipName.getStrValue(), originalTipName);
    EXPECT_EQ(document()->LastModifiedDate.getStrValue(), originalModifiedDate);
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(), originalModifiedBy);
    EXPECT_EQ(readTextFile(path), originalBytes);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest,
       resilientSaveOutcomeRefreshesIdentityAfterThrowingLegacyAdoptionObservers)
{
    ScopedTemporaryDirectory temporary("fc_resilient_identity_adoption_");
    const auto original = temporary.path / "original.FCStd";
    const auto attempted = temporary.path / "resilient-adoption.FCStd";
    ASSERT_EQ(document()->saveAsWithOutcome(original.string().c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    std::vector<std::string> events;
    int throwingDocumentCalls = 0;
    int laterDocumentCalls = 0;
    int throwingRelabelCalls = 0;
    int laterRelabelCalls = 0;
    int authoritativeRefreshCalls = 0;
    std::string refreshedFileName;
    std::string refreshedLabel;
    auto throwingDocumentConnection = document()->signalChanged.connect(
        [&](const App::Document&, const App::Property&) {
            ++throwingDocumentCalls;
            events.emplace_back("ThrowingDocumentObserver");
            throw Base::RuntimeError("legacy document adoption observer failure");
        });
    auto laterDocumentConnection = document()->signalChanged.connect(
        [&](const App::Document&, const App::Property&) { ++laterDocumentCalls; });
    auto throwingRelabelConnection = App::GetApplication().signalRelabelDocument.connect(
        [&](const App::Document& changed) {
            if (&changed == document()) {
                ++throwingRelabelCalls;
                events.emplace_back("ThrowingGlobalRelabelObserver");
                throw Base::RuntimeError("legacy global relabel observer failure");
            }
        });
    auto laterRelabelConnection = App::GetApplication().signalRelabelDocument.connect(
        [&](const App::Document& changed) {
            if (&changed == document()) {
                ++laterRelabelCalls;
            }
        });
    auto throwingOutcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) {
            events.emplace_back("ThrowingOutcomeObserver");
            throw Base::RuntimeError("outcome observer failure before core refresh");
        });
    auto authoritativeOutcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document& changed, const App::DocumentSaveOutcome& outcome) {
            ++authoritativeRefreshCalls;
            refreshedFileName = changed.FileName.getStrValue();
            refreshedLabel = changed.Label.getStrValue();
            EXPECT_EQ(outcome.intent, App::DocumentSaveIntent::SaveAs);
            EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
            EXPECT_TRUE(outcome.durabilityVerified);
            EXPECT_FALSE(changed.hasPendingFileChanges());
            EXPECT_TRUE(std::filesystem::exists(attempted));
            events.emplace_back("AuthoritativeOutcomeRefresh");
        });

    const auto outcome = document()->saveAsWithOutcome(attempted.string().c_str(), true);
    authoritativeOutcomeConnection.disconnect();
    throwingOutcomeConnection.disconnect();
    laterRelabelConnection.disconnect();
    throwingRelabelConnection.disconnect();
    laterDocumentConnection.disconnect();
    throwingDocumentConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_GT(throwingDocumentCalls, 0);
    EXPECT_EQ(laterDocumentCalls, 0);
    EXPECT_EQ(throwingRelabelCalls, 1);
    EXPECT_EQ(laterRelabelCalls, 0);
    EXPECT_EQ(authoritativeRefreshCalls, 1);
    EXPECT_EQ(refreshedFileName, attempted.string());
    EXPECT_EQ(refreshedLabel, "resilient-adoption");
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events.back(), "AuthoritativeOutcomeRefresh");
}

TEST_F(DocumentCollaborationBoundaryTest, failedSaveAsRestoresIdentityAndPendingState)
{
    auto* object = document()->addObject("App::FeatureTest", "FailedSaveAs");
    ASSERT_NE(object, nullptr);
    const std::string originalLabel = document()->Label.getStrValue();
    ScopedTemporaryDirectory temporary("fc_failed_save_as_");
    const auto blockedParent = temporary.path / "not-a-directory";
    {
        std::ofstream blocker(blockedParent, std::ios::binary);
        blocker << "blocks directory creation";
    }
    const auto invalidDestination = blockedParent / "destination.FCStd";

    int outcomes = 0;
    auto connection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) { ++outcomes; });
    const auto outcome = document()->saveAsWithOutcome(
        invalidDestination.string().c_str(), true);
    connection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_TRUE(document()->FileName.getStrValue().empty());
    EXPECT_EQ(document()->Label.getStrValue(), originalLabel);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::NotSaved);
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
    EXPECT_EQ(outcomes, 1);
}

TEST_F(DocumentCollaborationBoundaryTest, structuredMissingPathReportsOneFailedOutcome)
{
    int outcomes = 0;
    auto connection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) { ++outcomes; });
    const auto outcome = document()->saveWithOutcome();
    connection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(outcome.errorCode, "MISSING_CANONICAL_PATH");
    EXPECT_EQ(outcomes, 1);
}

TEST_F(DocumentCollaborationBoundaryTest, transactionSavepointsFollowUndoRedoAndAbort)
{
    auto* object = document()->addObject("App::FeatureTest", "UndoSavepoint");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_undo_savepoint_");
    const auto path = (temporary.path / "undo.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_FALSE(document()->hasPendingFileChanges());

    document()->openTransaction("dirty after savepoint");
    object->Label.setValue("After savepoint");
    document()->commitTransaction();
    ASSERT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));

    ASSERT_TRUE(document()->undo());
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);

    ASSERT_TRUE(document()->redo());
    EXPECT_TRUE(document()->hasPendingFileChanges());

    ASSERT_TRUE(document()->undo());
    document()->openTransaction("aborted change");
    object->Label.setValue("Abort me");
    ASSERT_TRUE(document()->hasPendingFileChanges());
    document()->abortTransaction();
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, undoPreservesLaterNonTransactionalCategoryChanges)
{
    auto* object = document()->addObject("App::FeatureTest", "InterleavedSavepoint");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_interleaved_savepoint_");
    const auto path = (temporary.path / "interleaved.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    document()->openTransaction("model transaction");
    object->Label.setValue("Transactional model change");
    document()->commitTransaction();
    document()->markFileChange(App::DocumentFileChange::Appearance);
    ASSERT_TRUE(
        document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Appearance));

    ASSERT_TRUE(document()->undo());
    EXPECT_FALSE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    EXPECT_TRUE(
        document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Appearance));
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, undoPreservesStickyChangeInTheSameCategory)
{
    auto* object = document()->addObject("App::FeatureTest", "ComposedSavepoint");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_composed_savepoint_");
    const auto path = (temporary.path / "composed.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    document()->openTransaction("transactional model change");
    object->Label.setValue("transactional");
    document()->commitTransaction();

    // Compose the transaction with a later non-transactional change, return
    // through redo, and establish a new canonical savepoint. Undoing the old
    // transaction must still move away from that savepoint.
    ASSERT_TRUE(document()->undo());
    document()->markFileChange(
        App::DocumentFileChange::Model, App::DocumentFileChangeOwnership::Sticky);
    ASSERT_TRUE(document()->redo());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_FALSE(document()->hasPendingFileChanges());

    ASSERT_TRUE(document()->undo());
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, abortPreservesStickyChangeDuringActiveTransaction)
{
    auto* object = document()->addObject("App::FeatureTest", "ActiveSticky");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_active_sticky_");
    const auto path = (temporary.path / "active-sticky.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    document()->openTransaction("transaction with external sticky change");
    object->Label.setValue("transactional");
    document()->markFileChange(
        App::DocumentFileChange::Model, App::DocumentFileChangeOwnership::Sticky);
    document()->abortTransaction();

    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, persistentMutationSignalRepeatsWithinOneDirtyCategory)
{
    auto* object = document()->addObject("App::FeatureTest", "RepeatedDirtySignal");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_repeated_dirty_signal_");
    const auto path = (temporary.path / "signals.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    int notifications = 0;
    auto connection = document()->signalFileChangeStateChanged().connect(
        [&](const App::Document&) { ++notifications; });
    object->Label.setValue("First dirty value");
    object->Label.setValue("Second dirty value");
    connection.disconnect();

    EXPECT_GE(notifications, 2)
        << "autosave consumers need a signal for later Model-to-Model mutations";
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, compatibilityClearCannotEraseTrackedChanges)
{
    auto* object = document()->addObject("App::FeatureTest", "CompatibilityDirty" );
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_compatibility_dirty_");
    const auto path = (temporary.path / "compatibility.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    document()->setCompatibilityFileModified(true);
    ASSERT_TRUE(document()->hasPendingFileChanges());
    document()->setCompatibilityFileModified(false);
    EXPECT_FALSE(document()->hasPendingFileChanges());

    object->Label.setValue("Tracked model change");
    ASSERT_TRUE(document()->hasPendingFileChanges());
    document()->setCompatibilityFileModified(false);
    EXPECT_TRUE(document()->hasPendingFileChanges())
        << "legacy modified=false may clear only its compatibility marker";
}

TEST_F(DocumentCollaborationBoundaryTest, netCleanCompatibilityTransactionStaysCleanAcrossHistory)
{
    auto* object = document()->addObject("App::FeatureTest", "CompatibilityHistory");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_compatibility_net_clean_");
    const auto path = (temporary.path / "compatibility-net-clean.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    document()->openTransaction("net clean compatibility marker");
    object->Label.setValue("Compatibility history changed");
    document()->setCompatibilityFileModified(true);
    document()->setCompatibilityFileModified(false);
    document()->commitTransaction();
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(document()->undo());
    EXPECT_TRUE(document()->hasPendingFileChanges());
    ASSERT_TRUE(document()->redo());
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, propertyStatusTrackingHonorsPersistenceFlags)
{
    auto* object = document()->addObject("App::FeatureTest", "StatusTracking");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyString", "TrackedStatus");
    ASSERT_NE(property, nullptr);
    ScopedTemporaryDirectory temporary("fc_property_status_tracking_");
    const auto path = (temporary.path / "status.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    property->setStatus(App::Property::NoModify, true);
    EXPECT_FALSE(document()->hasPendingFileChanges());

    property->setStatus(App::Property::NoModify, false);
    EXPECT_FALSE(document()->hasPendingFileChanges());

    property->setStatus(App::Property::Hidden, true);
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
}

TEST_F(DocumentCollaborationBoundaryTest, transientStatusTransitionsTriggerCanonicalWrites)
{
    auto* object = document()->addObject("App::FeatureTest", "TransientStatusTracking");
    ASSERT_NE(object, nullptr);
    auto* persistent = object->addDynamicProperty(
        "App::PropertyString", "BecomesTransient");
    auto* dynamicTransient = object->addDynamicProperty(
        "App::PropertyString", "TransientSchema", nullptr, nullptr, App::Prop_Transient);
    ASSERT_NE(persistent, nullptr);
    ASSERT_NE(dynamicTransient, nullptr);
    static_cast<App::PropertyString*>(persistent)->setValue("persistent value");
    static_cast<App::PropertyString*>(dynamicTransient)->setValue("transient value");

    ScopedTemporaryDirectory temporary("fc_transient_status_");
    const auto path = (temporary.path / "transient-status.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    persistent->setStatus(App::Property::Transient, true);
    ASSERT_TRUE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    dynamicTransient->setStatus(App::Property::Hidden, true);
    ASSERT_TRUE(document()->hasPendingFileChanges())
        << "dynamic transient schema/status remains serialized";
    EXPECT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);
}

TEST_F(DocumentCollaborationBoundaryTest,
       staticTransientPropertyStatusTransitionTriggersCanonicalWrite)
{
    auto* object = document()->addObject("App::FeatureTest", "StaticTransientStatusTracking");
    ASSERT_NE(object, nullptr);
    auto* property = object->getPropertyByName("TypeTransient");
    ASSERT_NE(property, nullptr);
    ASSERT_TRUE(property->testStatus(App::Property::PropTransient));

    ScopedTemporaryDirectory temporary("fc_static_transient_status_");
    const auto path = (temporary.path / "static-transient-status.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    property->setStatus(App::Property::Hidden, true);
    ASSERT_TRUE(document()->hasPendingFileChanges())
        << "serialized Hidden status on a static Prop_Transient property must be tracked";
    EXPECT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);
}

TEST_F(DocumentCollaborationBoundaryTest, documentDynamicSchemaChangesArePersistent)
{
    ScopedTemporaryDirectory temporary("fc_document_schema_");
    const auto path = (temporary.path / "document-schema.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto* property = document()->addDynamicProperty("App::PropertyString", "DocumentSchema");
    ASSERT_NE(property, nullptr);
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(document()->removeDynamicProperty("DocumentSchema"));
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
}

TEST_F(DocumentCollaborationBoundaryTest,
       transientDynamicSchemaTracksStructureButNotValueAndNoPersistStaysClean)
{
    auto* object = document()->addObject("App::FeatureTest", "TransientDynamicSchema");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_transient_dynamic_schema_");
    const auto path = (temporary.path / "transient-dynamic-schema.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto* property = dynamic_cast<App::PropertyString*>(object->addDynamicProperty(
        "App::PropertyString", "TransientSchema", "Original group", "Original documentation",
        App::Prop_Transient));
    ASSERT_NE(property, nullptr);
    ASSERT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    property->setValue("transient value only");
    EXPECT_FALSE(document()->hasPendingFileChanges());

    ASSERT_TRUE(object->renameDynamicProperty(property, "RenamedTransientSchema"));
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(object->changeDynamicProperty(
        property, "Renamed group", "Renamed documentation"));
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(object->changeDynamicProperty(
        property, "Renamed group", "Renamed documentation"));
    EXPECT_FALSE(document()->hasPendingFileChanges());
    ASSERT_TRUE(object->changeDynamicProperty(property, nullptr, nullptr));
    EXPECT_FALSE(document()->hasPendingFileChanges());

    document()->openTransaction("dynamic metadata is not undo payload");
    ASSERT_TRUE(object->changeDynamicProperty(
        property, "Aborted group", "Aborted documentation"));
    document()->abortTransaction();
    EXPECT_STREQ(object->getPropertyGroup(property), "Aborted group");
    EXPECT_STREQ(object->getPropertyDocumentation(property), "Aborted documentation");
    EXPECT_TRUE(document()->getPendingFileChanges().testFlag(App::DocumentFileChange::Model));
    EXPECT_TRUE(document()->hasPendingFileChanges());

    ASSERT_TRUE(object->removeDynamicProperty("RenamedTransientSchema"));
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    auto* noPersist = object->addDynamicProperty(
        "App::PropertyString", "NoPersistSchema", "Group", "Documentation", App::Prop_NoPersist);
    ASSERT_NE(noPersist, nullptr);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    ASSERT_TRUE(object->renameDynamicProperty(noPersist, "RenamedNoPersistSchema"));
    ASSERT_TRUE(object->changeDynamicProperty(
        noPersist, "Changed group", "Changed documentation"));
    ASSERT_TRUE(object->removeDynamicProperty("RenamedNoPersistSchema"));
    EXPECT_FALSE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, documentTransientDynamicSchemaIsFileRelevant)
{
    ScopedTemporaryDirectory temporary("fc_document_transient_schema_");
    const auto path = (temporary.path / "document-transient-schema.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto* property = document()->addDynamicProperty(
        "App::PropertyString", "DocumentTransientSchema", "Group", "Documentation",
        App::Prop_Transient);
    ASSERT_NE(property, nullptr);
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(document()->renameDynamicProperty(property, "RenamedDocumentTransientSchema"));
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(document()->changeDynamicProperty(
        property, "Changed group", "Changed documentation"));
    ASSERT_TRUE(document()->hasPendingFileChanges());
    ASSERT_EQ(document()->saveWithOutcome().disposition,
              App::DocumentSaveDisposition::Written);

    ASSERT_TRUE(document()->removeDynamicProperty("RenamedDocumentTransientSchema"));
    EXPECT_TRUE(document()->hasPendingFileChanges());
}

TEST_F(DocumentCollaborationBoundaryTest, mutationAfterSerializationRemainsPending)
{
    auto* object = document()->addObject("App::FeatureTest", "ReentrantSave");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_reentrant_save_");
    const auto path = (temporary.path / "reentrant.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto connection = document()->signalFinishSave.connect(
        [&](const App::Document&, const std::string&) {
            object->Label.setValue("Changed after serialization");
        });
    const auto outcome = document()->forceSave();
    connection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(outcome.pendingChanges.testFlag(App::DocumentFileChange::Model));
}

TEST_F(DocumentCollaborationBoundaryTest, throwingFinishObserverDoesNotReclassifyDurableSave)
{
    auto* object = document()->addObject("App::FeatureTest", "ThrowingFinish");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_throwing_finish_");
    const auto path = (temporary.path / "throwing-finish.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    auto connection = document()->signalFinishSave.connect(
        [&](const App::Document&, const std::string&) {
            object->Label.setValue("Changed by finish observer");
            throw Base::RuntimeError("finish observer failure");
        });
    const auto outcome = document()->forceSave();
    connection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_TRUE(document()->hasPendingFileChanges());
    EXPECT_TRUE(outcome.pendingChanges.testFlag(App::DocumentFileChange::Model));
}

TEST_F(DocumentCollaborationBoundaryTest, throwingOutcomeObserverDoesNotEscapeStructuredSave)
{
    auto* object = document()->addObject("App::FeatureTest", "ThrowingOutcome");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_throwing_outcome_");
    const auto path = (temporary.path / "throwing-outcome.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(path.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    object->Label.setValue("Dirty before observer failure");
    auto outcomeConnection = document()->signalSaveOutcome().connect(
        [](const App::Document&, const App::DocumentSaveOutcome&) {
            throw Base::RuntimeError("outcome observer failure");
        });
    auto outcomeCloneFailureArmed = std::make_shared<std::atomic<bool>>(false);
    auto outcomeCloneFailure = document()->signalSaveOutcome().underlying().connect(
        ThrowOnArmedOutcomeCopy(outcomeCloneFailureArmed));
    auto stateConnection = document()->signalFileChangeStateChanged().connect(
        [](const App::Document&) {
            throw Base::RuntimeError("file-state observer failure");
        });
    int laterStateObservers = 0;
    int laterOutcomeObservers = 0;
    auto laterStateConnection = document()->signalFileChangeStateChanged().connect(
        [&](const App::Document&) { ++laterStateObservers; });
    auto laterOutcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) {
            ++laterOutcomeObservers;
        });
    outcomeCloneFailureArmed->store(true, std::memory_order_release);
    const auto outcome = document()->saveWithOutcome();
    laterOutcomeConnection.disconnect();
    laterStateConnection.disconnect();
    stateConnection.disconnect();
    outcomeCloneFailure.disconnect();
    outcomeConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Written);
    EXPECT_TRUE(outcome.fileWritten);
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_TRUE(std::filesystem::exists(path));
    EXPECT_GT(laterStateObservers, 0)
        << "a throwing extension must not starve later App/Gui/autosave observers";
    EXPECT_EQ(laterOutcomeObservers, 1);
}

TEST_F(DocumentCollaborationBoundaryTest,
       nonStandardSaveAsObserverFailureRestoresCompleteDocumentIdentity)
{
    ScopedTemporaryDirectory temporary("fc_nonstd_save_as_");
    const auto originalPath = (temporary.path / "original.FCStd").string();
    const auto attemptedPath = (temporary.path / "attempted.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(originalPath.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    const std::string originalFileName = document()->FileName.getStrValue();
    const std::string originalLabel = document()->Label.getStrValue();
    const std::string originalUid = document()->Uid.getValueStr();
    const std::string originalTransientDir = document()->TransientDir.getStrValue();
    const std::string originalTipName = document()->TipName.getStrValue();
    const std::string originalModifiedDate = document()->LastModifiedDate.getStrValue();
    const std::string originalModifiedBy = document()->LastModifiedBy.getStrValue();
    int outcomes = 0;
    auto outcomeConnection = document()->signalSaveOutcome().connect(
        [&](const App::Document&, const App::DocumentSaveOutcome&) { ++outcomes; });
    auto startConnection = document()->signalStartSave.connect(
        [](const App::Document&, const std::string&) { throw 17; });

    const auto outcome = document()->saveAsWithOutcome(attemptedPath.c_str(), true);
    startConnection.disconnect();
    outcomeConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_FALSE(outcome.fileWritten);
    EXPECT_EQ(outcome.errorCode, "FILE_WRITE_FAILED");
    EXPECT_EQ(outcomes, 1);
    EXPECT_EQ(document()->FileName.getStrValue(), originalFileName);
    EXPECT_EQ(document()->Label.getStrValue(), originalLabel);
    EXPECT_EQ(document()->Uid.getValueStr(), originalUid);
    EXPECT_EQ(document()->TransientDir.getStrValue(), originalTransientDir);
    EXPECT_EQ(document()->TipName.getStrValue(), originalTipName);
    EXPECT_EQ(document()->LastModifiedDate.getStrValue(), originalModifiedDate);
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(), originalModifiedBy);
    EXPECT_EQ(outcome.canonicalPath, originalFileName);
    EXPECT_EQ(outcome.targetPath, attemptedPath);
    EXPECT_FALSE(std::filesystem::exists(attemptedPath));
}

TEST_F(DocumentCollaborationBoundaryTest,
       saveAsRollbackSuppressesThrowingIdentityObserverAndRestoresTransientDirectory)
{
    ScopedTemporaryDirectory temporary("fc_save_as_rollback_observer_");
    const auto originalPath = (temporary.path / "original.FCStd").string();
    const auto attemptedPath = (temporary.path / "attempted.FCStd").string();
    ASSERT_EQ(document()->saveAsWithOutcome(originalPath.c_str()).disposition,
              App::DocumentSaveDisposition::Written);

    const std::string originalLabel = document()->Label.getStrValue();
    const std::string originalUid = document()->Uid.getValueStr();
    const std::string originalTransientDir = document()->TransientDir.getStrValue();
    const auto sentinel = std::filesystem::path(originalTransientDir) / "rollback-sentinel";
    const std::string originalTipName = document()->TipName.getStrValue();
    const std::string originalModifiedDate = document()->LastModifiedDate.getStrValue();
    const std::string originalModifiedBy = document()->LastModifiedBy.getStrValue();
    {
        std::ofstream marker(sentinel, std::ios::binary);
        marker << "must return to original transient directory";
    }

    int observedRestorationNotifications = 0;
    auto changeConnection = document()->signalChanged.connect(
        [&](const App::Document& changed, const App::Property&) {
            if (changed.FileName.getStrValue() == originalPath) {
                ++observedRestorationNotifications;
                throw Base::RuntimeError("identity restoration observer must be suppressed");
            }
        });
    auto startConnection = document()->signalStartSave.connect(
        [](const App::Document&, const std::string&) { throw Base::RuntimeError("write failure"); });

    const auto outcome = document()->saveAsWithOutcome(attemptedPath.c_str(), true);
    startConnection.disconnect();
    changeConnection.disconnect();

    EXPECT_EQ(outcome.disposition, App::DocumentSaveDisposition::Failed);
    EXPECT_EQ(outcome.errorCode, "FILE_WRITE_FAILED");
    EXPECT_EQ(observedRestorationNotifications, 0);
    EXPECT_EQ(document()->FileName.getStrValue(), originalPath);
    EXPECT_EQ(document()->Label.getStrValue(), originalLabel);
    EXPECT_EQ(document()->Uid.getValueStr(), originalUid);
    EXPECT_EQ(document()->TransientDir.getStrValue(), originalTransientDir);
    EXPECT_EQ(document()->TipName.getStrValue(), originalTipName);
    EXPECT_EQ(document()->LastModifiedDate.getStrValue(), originalModifiedDate);
    EXPECT_EQ(document()->LastModifiedBy.getStrValue(), originalModifiedBy);
    EXPECT_TRUE(std::filesystem::exists(sentinel));
    EXPECT_FALSE(std::filesystem::exists(attemptedPath));
    EXPECT_FALSE(document()->hasPendingFileChanges());
    EXPECT_EQ(document()->getFileChangeState(), App::DocumentFileState::Clean);
    EXPECT_TRUE(document()->lastCanonicalSaveFailed());
}

TEST_F(DocumentCollaborationBoundaryTest, nativeSaveAsPolicyDoesNotClobberByDefault)
{
    ScopedTemporaryDirectory temporary("fc_native_save_as_policy_");
    const auto occupiedPath = (temporary.path / "occupied.FCStd").string();
    const auto availablePath = (temporary.path / "available.FCStd").string();
    {
        std::ofstream occupied(occupiedPath, std::ios::binary);
        occupied << "preserve existing destination";
    }

    EXPECT_EQ(document()->saveAsWithPolicy(occupiedPath.c_str(), false),
              App::DocumentSaveAsStatus::DestinationExists);
    EXPECT_TRUE(document()->FileName.getStrValue().empty());
    EXPECT_EQ(document()->saveAsWithPolicy(availablePath.c_str(), false),
              App::DocumentSaveAsStatus::Saved);
    EXPECT_EQ(document()->FileName.getStrValue(), availablePath);
    EXPECT_EQ(document()->saveAsWithPolicy(availablePath.c_str(), false),
              App::DocumentSaveAsStatus::Saved)
        << "saving the document's current path is not an overwrite conflict";
}

TEST_F(DocumentCollaborationBoundaryTest, saveObserverMutationIsNotSuppressed)
{
    auto* object = document()->addObject("App::FeatureTest", "SaveObserverIngress");
    ASSERT_NE(object, nullptr);
    ScopedTemporaryDirectory temporary("fc_collaboration_save_observer_");
    const auto path = (temporary.path / "observer.FCStd").string();
    ASSERT_TRUE(document()->saveAs(path.c_str()));

    int observerCalls = 0;
    auto connection = document()->signalStartSave.connect(
        [&](const App::Document&, const std::string&) {
            ++observerCalls;
            object->Label.setValue("ChangedBySaveObserver");
        }
    );
    const auto before = captureFor(object->getNameInDocument());
    ASSERT_EQ(document()->forceSave().disposition, App::DocumentSaveDisposition::Written);
    connection.disconnect();

    EXPECT_EQ(observerCalls, 1);
    EXPECT_STREQ(object->Label.getValue(), "ChangedBySaveObserver");
    expectExactDeltasAndConflicts(before, {0, 1, 0, 0, 0}, "save start observer");
}

TEST_F(DocumentCollaborationBoundaryTest, documentTipPublishesEveryMutation)
{
    auto* object = document()->addObject("App::FeatureTest", "DocumentTipIngress");
    ASSERT_NE(object, nullptr);

    auto before = captureFor(object->getNameInDocument());
    document()->Tip.setValue(object);
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "Document::Tip");

    before = captureFor(object->getNameInDocument());
    EXPECT_NO_THROW(document()->Tip.setValue(nullptr));
    EXPECT_EQ(document()->Tip.getValue(), nullptr);
    expectExactDeltasAndConflicts(before, {0, 0, 0, 0, 1}, "Document::Tip clear");
}

TEST_F(DocumentCollaborationBoundaryTest, clearDocumentPublishesRemovals)
{
    auto* object = document()->addObject("App::FeatureTest", "ClearDocumentIngress");
    ASSERT_NE(object, nullptr);
    const std::string objectName = object->getNameInDocument();
    const std::string firstIncarnation = document()->collaborationObjectIdentity(*object);
    const auto keys = dependencyKeysFor(objectName);

    auto before = revisions().capture(keys);
    EXPECT_NO_THROW(document()->clearDocument());
    EXPECT_EQ(document()->getObject(objectName.c_str()), nullptr);
    expectExactDeltasAndConflicts(
        before,
        {1, 0, 1, 1, 1},
        "Document::clearDocument"
    );

    auto* replacement = document()->addObject("App::FeatureTest", objectName.c_str());
    ASSERT_NE(replacement, nullptr);
    EXPECT_NE(document()->collaborationObjectIdentity(*replacement), firstIncarnation);
}

TEST_F(DocumentCollaborationBoundaryTest, addEntryPointsAttachAndPublishWithoutExternalCapability)
{
    auto before = captureFor("CapabilityFreeTypedObject");
    auto* typed = document()->addObject("App::FeatureTest", "CapabilityFreeTypedObject");
    ASSERT_NE(typed, nullptr);
    expectExactDeltasAndConflicts(before, {1, 0, 0, 1, 0}, "typed add entry point");

    before = captureFor("CapabilityFreeBatchObject");
    const auto batch =
        document()->addObjects("App::FeatureTest", {"CapabilityFreeBatchObject"});
    ASSERT_EQ(batch.size(), 1U);
    EXPECT_EQ(document()->getObject("CapabilityFreeBatchObject"), batch.front());
    expectExactDeltasAndConflicts(before, {1, 0, 0, 1, 0}, "batch add entry point");

    auto external = std::make_unique<App::FeatureTest>();
    auto* externalRaw = external.get();
    before = captureFor("CapabilityFreeExternalObject");
    EXPECT_NO_THROW(document()->addObject(externalRaw, "CapabilityFreeExternalObject"));
    external.release();
    EXPECT_EQ(externalRaw->getDocument(), document());
    EXPECT_EQ(document()->getObject("CapabilityFreeExternalObject"), externalRaw);
    expectExactDeltasAndConflicts(before, {1, 0, 0, 1, 0}, "external add entry point");
}

TEST_F(DocumentCollaborationBoundaryTest, throwingAddObserverStillPublishesSurvivingObject)
{
    const std::string objectName = "ThrowingAddObserverIngress";
    auto connection = document()->signalChangedObject.connect(
        [&](const App::DocumentObject& changedObject, const App::Property& changedProperty) {
            if (std::string_view(changedObject.getNameInDocument()) == objectName
                && std::string_view(changedProperty.getName()) == "Label") {
                throw Base::RuntimeError("intentional add observer failure");
            }
        }
    );
    const auto before = captureFor(objectName);
    EXPECT_THROW(
        document()->addObject("App::FeatureTest", objectName.c_str()),
        Base::RuntimeError
    );
    connection.disconnect();

    auto* surviving = document()->getObject(objectName.c_str());
    ASSERT_NE(surviving, nullptr);
    EXPECT_FALSE(document()->collaborationObjectIdentity(*surviving).empty());
    expectExactDeltasAndConflicts(
        before,
        {1, 0, 0, 1, 0},
        "throwing add observer surviving state"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, throwingDeleteObserverPublishesSurvivingPartialState)
{
    const std::string objectName = "ThrowingDeleteObserverIngress";
    auto* object = document()->addObject("App::FeatureTest", objectName.c_str());
    ASSERT_NE(object, nullptr);
    auto connection = document()->signalDeletedObject.connect(
        [&](const App::DocumentObject& deleting) {
            if (&deleting == object) {
                throw Base::RuntimeError("intentional delete observer failure");
            }
        }
    );
    const auto before = captureFor(objectName);
    EXPECT_THROW(document()->removeObject(objectName.c_str()), Base::RuntimeError);
    connection.disconnect();

    EXPECT_EQ(document()->getObject(objectName.c_str()), object);
    expectExactDeltasAndConflicts(
        before,
        {1, 0, 0, 1, 0},
        "throwing delete observer surviving state"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, throwingTipObserverPublishesLateRemovalBoundaryOnce)
{
    const std::string objectName = "ThrowingTipObserverIngress";
    auto* object = document()->addObject("App::FeatureTest", objectName.c_str());
    ASSERT_NE(object, nullptr);
    document()->Tip.setValue(object);

    auto connection = document()->signalChanged.connect(
        [&](const App::Document&, const App::Property& changedProperty) {
            if (&changedProperty == &document()->Tip) {
                throw Base::RuntimeError("intentional late Tip observer failure");
            }
        }
    );
    const auto before = captureFor(objectName);
    EXPECT_THROW(document()->removeObject(objectName.c_str()), Base::RuntimeError);
    connection.disconnect();

    EXPECT_EQ(document()->getObject(objectName.c_str()), object);
    EXPECT_EQ(document()->Tip.getValue(), nullptr);
    expectExactDeltasAndConflicts(
        before,
        {1, 0, 0, 1, 0},
        "late throwing Tip observer removal state"
    );
}

TEST_F(DocumentCollaborationBoundaryTest, propertyMutationFrameCoversInlineNotifications)
{
    auto* doc = document();
    ASSERT_NE(doc, nullptr);
    const std::string name = doc->getName();
    ASSERT_FALSE(doc->propertyMutationFrameActive());

    bool beforeObserved = false;
    bool beforeFrameActive = false;
    bool changedObserved = false;
    bool changedFrameActive = false;
    auto beforeConnection = doc->signalBeforeChange.connect(
        [&](const App::Document& observed, const App::Property& property) {
            if (&observed == doc && &property == &doc->Label) {
                beforeObserved = true;
                beforeFrameActive = doc->propertyMutationFrameActive();
            }
        }
    );
    auto changedConnection = doc->signalChanged.connect(
        [&](const App::Document& observed, const App::Property& property) {
            if (&observed == doc && &property == &doc->Label) {
                changedObserved = true;
                changedFrameActive = doc->propertyMutationFrameActive();
            }
        }
    );

    doc->Label.setValue("property frame notification test");
    beforeConnection.disconnect();
    changedConnection.disconnect();

    EXPECT_TRUE(beforeObserved);
    EXPECT_TRUE(beforeFrameActive);
    EXPECT_TRUE(changedObserved);
    EXPECT_TRUE(changedFrameActive);
    EXPECT_FALSE(doc->propertyMutationFrameActive());
    EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, applicationCloseCrossesTheLifecycleRegistryBoundary)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name = App::GetApplication().getUniqueDocumentName("collaborationClose");
    auto* closing = App::GetApplication().newDocument(name.c_str(), "collaborationClose", flags);
    ASSERT_NE(closing, nullptr);
    const auto liveIdentity = closing->collaborationIdentity();
    ASSERT_EQ(liveIdentity.state, App::DocumentLifecycleState::Live);

    bool observedClosingIdentity = false;
    auto connection = App::GetApplication().signalDeleteDocument.connect(
        [&](const App::Document& observed) {
            if (&observed != closing) {
                return;
            }
            observedClosingIdentity = true;
            const auto registryIdentity = observed.collaborationIdentity();
            const auto revisionIdentity = observed.collaborationRevisions().documentIdentity();
            ASSERT_TRUE(revisionIdentity.has_value());
            EXPECT_EQ(revisionIdentity->documentInstanceId, registryIdentity.instanceId);
            EXPECT_EQ(revisionIdentity->lifecycleEpoch, registryIdentity.lifecycleEpoch);
            EXPECT_EQ(registryIdentity.state, App::DocumentLifecycleState::Closing);
        }
    );

    ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    connection.disconnect();
    EXPECT_TRUE(observedClosingIdentity);

    const auto tombstone = App::GetApplication().collaborationRegistry().identity(
        liveIdentity.instanceId
    );
    ASSERT_TRUE(tombstone.has_value());
    EXPECT_EQ(tombstone->state, App::DocumentLifecycleState::Closed);
    EXPECT_NE(tombstone->lifecycleEpoch, liveIdentity.lifecycleEpoch);
    EXPECT_EQ(
        App::GetApplication().collaborationRegistry().validate(
            tombstone->instanceId,
            tombstone->lifecycleEpoch
        ),
        App::DocumentIdentityValidation::NotLive
    );
}

TEST_F(DocumentCollaborationBoundaryTest,
       resilientStabilizationPreservesHistoricalBaseCopySemantics)
{
    App::ResilientSignal<void(const App::Document&)> signal;
    auto& historicalBase =
        static_cast<fastsignals::signal<void(const App::Document&)>&>(signal);
    auto copyFailureArmed = std::make_shared<std::atomic<bool>>(false);
    auto connection = historicalBase.connect(ThrowOnArmedCopy(copyFailureArmed));

    EXPECT_NO_THROW(signal(*document()));
    copyFailureArmed->store(true, std::memory_order_release);
    EXPECT_THROW(historicalBase(*document()), std::bad_alloc);
    connection.disconnect();
}

TEST_F(DocumentCollaborationBoundaryTest,
       throwingEarlyAndLateLifecycleObserversCannotInterruptCloseCleanup)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name =
        App::GetApplication().getUniqueDocumentName("resilientCollaborationClose");
    auto* closing = App::GetApplication().newDocument(
        name.c_str(), "resilientCollaborationClose", flags);
    ASSERT_NE(closing, nullptr);
    const auto liveIdentity = closing->collaborationIdentity();
    bool destructionObserved = false;
    auto* destructionProbe = new CloseDestructionProbeFeature;
    destructionProbe->destroyed = &destructionObserved;
    closing->addObject(destructionProbe, "CloseDestructionProbe");

    std::vector<std::string> events;
    bool preDeleteSawClosing = false;
    bool preDeleteSawMapEntry = false;
    bool postDeleteSawMapRemoval = false;
    // Connect through the historical public base type to model an observer
    // compiled against the pre-resilient Application ABI.
    auto& legacyPreDeleteSignal =
        static_cast<fastsignals::signal<void(const App::Document&)>&>(
            App::GetApplication().signalDeleteDocument);
    auto throwingPreDelete = legacyPreDeleteSignal.connect(
        [&](const App::Document& observed) {
            if (&observed == closing) {
                events.emplace_back("throwing-pre-delete");
                throw Base::RuntimeError("intentional pre-delete lifecycle observer failure");
            }
        });
    auto cloneFailureArmed = std::make_shared<std::atomic<bool>>(false);
    auto throwingClonePreDelete = legacyPreDeleteSignal.connect(
        ThrowOnArmedCopy(cloneFailureArmed));
    auto reentrantCopyArmed = std::make_shared<std::atomic<bool>>(false);
    auto reentrantCopyObserved = std::make_shared<std::atomic<bool>>(false);
    auto reentrantCopyPreDelete = legacyPreDeleteSignal.connect(
        ReentrantSignalCopy(
            &legacyPreDeleteSignal, reentrantCopyArmed, reentrantCopyObserved));
    auto laterPreDelete = App::GetApplication().signalDeleteDocument.connect(
        [&](const App::Document& observed) {
            if (&observed == closing) {
                events.emplace_back("later-pre-delete");
                preDeleteSawClosing =
                    observed.collaborationIdentity().state
                    == App::DocumentLifecycleState::Closing;
                preDeleteSawMapEntry =
                    App::GetApplication().getDocument(name.c_str()) == closing;
            }
        });

    cloneFailureArmed->store(true, std::memory_order_release);
    reentrantCopyArmed->store(true, std::memory_order_release);
    auto throwingPostDelete = App::GetApplication().signalDeletedDocument.connect([&] {
        events.emplace_back("throwing-post-delete");
        throw std::logic_error("intentional post-delete lifecycle observer failure");
    });
    auto laterPostDelete = App::GetApplication().signalDeletedDocument.connect([&] {
        events.emplace_back("later-post-delete");
        postDeleteSawMapRemoval =
            App::GetApplication().getDocument(name.c_str()) == nullptr;
    });

    bool closed = false;
    EXPECT_NO_THROW(closed = App::GetApplication().closeDocument(name.c_str()));
    laterPostDelete.disconnect();
    throwingPostDelete.disconnect();
    laterPreDelete.disconnect();
    reentrantCopyPreDelete.disconnect();
    throwingClonePreDelete.disconnect();
    throwingPreDelete.disconnect();

    EXPECT_TRUE(closed);
    EXPECT_TRUE(preDeleteSawClosing);
    EXPECT_TRUE(preDeleteSawMapEntry);
    EXPECT_TRUE(postDeleteSawMapRemoval);
    EXPECT_TRUE(destructionObserved);
    EXPECT_TRUE(reentrantCopyObserved->load(std::memory_order_acquire));
    const std::vector<std::string> expectedEvents {
        "throwing-pre-delete",
        "later-pre-delete",
        "throwing-post-delete",
        "later-post-delete",
    };
    EXPECT_EQ(events, expectedEvents);
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);

    const auto tombstone =
        App::GetApplication().collaborationRegistry().identity(liveIdentity.instanceId);
    ASSERT_TRUE(tombstone.has_value());
    EXPECT_EQ(tombstone->state, App::DocumentLifecycleState::Closed);
    EXPECT_NE(tombstone->lifecycleEpoch, liveIdentity.lifecycleEpoch);

    // Reusing the exact name proves the successful close left no stale
    // recompute tombstone or service-lifetime admission gate behind.
    auto* reused = App::GetApplication().newDocument(
        name.c_str(), "reusedAfterThrowingClose", flags);
    ASSERT_NE(reused, nullptr);
    EXPECT_EQ(reused->getName(), name);
    EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace
{
constexpr auto closeAllChildTestVariable = "FREECAD_CLOSE_ALL_TEST_CHILD";

struct CreationPublicationGate
{
    std::mutex mutex;
    std::condition_variable changed;
    bool reached = false;
    bool release = false;
};

CreationPublicationGate* creationPublicationGate = nullptr;

void pauseBeforeDocumentPublication(int stage)
{
    auto* gate = creationPublicationGate;
    if (!gate || stage != 3) {
        return;
    }
    std::unique_lock lock(gate->mutex);
    gate->reached = true;
    gate->changed.notify_all();
    gate->changed.wait(lock, [&] { return gate->release; });
}

QString closeAllTestName()
{
    const auto* test = testing::UnitTest::GetInstance()->current_test_info();
    return QString::fromUtf8(test->test_suite_name()) + QLatin1Char('.')
        + QString::fromUtf8(test->name());
}

bool isIsolatedCloseAllChild()
{
    return qEnvironmentVariable(closeAllChildTestVariable) == closeAllTestName();
}

void expectIsolatedCloseAllTest()
{
    const auto name = closeAllTestName();
    QTemporaryDir userHome;
    ASSERT_TRUE(userHome.isValid());
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto& key : environment.keys()) {
        if (key.startsWith(QStringLiteral("GTEST_"))) {
            environment.remove(key);
        }
    }
    environment.insert(QString::fromLatin1(closeAllChildTestVariable), name);
    environment.insert(QStringLiteral("FREECAD_USER_HOME"), userHome.path());
    environment.remove(QStringLiteral("FREECAD_USER_DATA"));
    environment.remove(QStringLiteral("FREECAD_USER_TEMP"));

    // Coverage can run a relinked App test binary from a separate tree.
    std::error_code executableError;
    const auto executable = boost::dll::program_location(executableError);
    ASSERT_FALSE(executableError) << executableError.message();
    QProcess child;
    child.setProcessEnvironment(environment);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QString::fromStdU16String(executable.u16string()),
                {QStringLiteral("--gtest_filter=") + name, QStringLiteral("--gtest_brief=0"),
                 QStringLiteral("--gtest_color=no")});
    const int timeout = static_cast<int>(
        tests::scaledTimeout(std::chrono::milliseconds(30'000)).count());
    ASSERT_TRUE(child.waitForStarted(timeout)) << child.errorString().toStdString();
    if (!child.waitForFinished(timeout)) {
        child.kill();
        child.waitForFinished();
        FAIL() << "Close All child timed out\n" << child.readAll().constData();
    }
    const auto output = child.readAll();
    ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << output.constData();
    ASSERT_EQ(child.exitCode(), 0) << output.constData();
    EXPECT_TRUE(output.contains(QByteArray("[       OK ] ") + name.toUtf8()))
        << output.constData();
    EXPECT_TRUE(output.contains("[  PASSED  ] 1 test.")) << output.constData();
}
}  // namespace

TEST_F(DocumentCollaborationBoundaryTest, closeAllClosesTwoLiveDocuments)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    ASSERT_LT(firstName, later.name);
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    auto* owner = document()->addObject("App::FeatureTest", "LinkOwner");
    auto* target = later.document->addObject("App::FeatureTest", "LinkTarget");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyLinkGlobal*>(
        owner->addDynamicProperty("App::PropertyLinkGlobal", "ExternalTarget"));
    ASSERT_NE(link, nullptr);
    link->setAllowExternal(true);
    link->setValue(target);
    ASSERT_EQ(link->getValue(), target);

    bool sawFirstPreDelete = false;
    fastsignals::scoped_connection connection = App::GetApplication().signalDeleteDocument.connect(
        [&](const App::Document& closing) {
            if (&closing != document()) {
                return;
            }
            sawFirstPreDelete = true;
            const auto firstDuringClose = App::GetApplication().collaborationRegistry().identity(firstIdentity.instanceId);
            const auto laterDuringClose = App::GetApplication().collaborationRegistry().identity(laterIdentity.instanceId);
            ASSERT_TRUE(firstDuringClose);
            ASSERT_TRUE(laterDuringClose);
            EXPECT_EQ(firstDuringClose->state, App::DocumentLifecycleState::Closing);
            EXPECT_EQ(laterDuringClose->state, App::DocumentLifecycleState::Closing);
            EXPECT_EQ(App::GetApplication().getDocument(later.name.c_str()), later.document);
            EXPECT_EQ(link->getValue(), target);
        });

    EXPECT_TRUE(App::GetApplication().closeAllDocuments());
    connection.disconnect();
    EXPECT_TRUE(sawFirstPreDelete);
    EXPECT_EQ(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(later.name.c_str()), nullptr);
    const auto firstClosed = App::GetApplication().collaborationRegistry().identity(firstIdentity.instanceId);
    const auto laterClosed = App::GetApplication().collaborationRegistry().identity(laterIdentity.instanceId);
    ASSERT_TRUE(firstClosed);
    ASSERT_TRUE(laterClosed);
    EXPECT_EQ(firstClosed->state, App::DocumentLifecycleState::Closed);
    EXPECT_EQ(laterClosed->state, App::DocumentLifecycleState::Closed);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRejectsReentrantLifecycleChangesAndResets)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    ASSERT_LT(firstName, later.name);
    ASSERT_EQ(application.getDocuments().size(), 2u);

    bool callbackRan = false;
    fastsignals::scoped_connection connection = application.signalDeleteDocument.connect(
        [&](const App::Document& closing) {
            if (&closing != document()) {
                return;
            }
            callbackRan = true;
            EXPECT_THROW(application.newDocument("CreatedDuringCloseAll"), Base::RuntimeError);
            EXPECT_EQ(application.getDocument("CreatedDuringCloseAll"), nullptr);
            EXPECT_FALSE(application.closeAllDocuments());
            EXPECT_FALSE(application.closeDocument(later.name.c_str()));
            EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
        });

    ASSERT_NO_THROW(App::Application::closeDocumentsForShutdown());
    connection.disconnect();
    EXPECT_TRUE(callbackRan);
    EXPECT_EQ(application.getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);

    // The batch guard must be released after success, so normal creation and
    // individual close can be used again.
    auto* reopened = application.newDocument("CreatedAfterCloseAll");
    ASSERT_NE(reopened, nullptr);
    const std::string reopenedName = reopened->getName();
    EXPECT_TRUE(application.closeDocument(reopenedName.c_str()));
    EXPECT_EQ(application.getDocument(reopenedName.c_str()), nullptr);
    EXPECT_TRUE(application.closeAllDocuments());
}

TEST_F(DocumentCollaborationBoundaryTest, singleCloseRefusesDuringPresentationMutation)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    const std::string name = document()->getName();
    const auto identity = document()->collaborationIdentity();
    {
        App::beginAtomicPresentationMutationTarget(*document());
        const auto release = qScopeGuard([&] {
            if (application.getDocument(name.c_str()) == document()) {
                App::endAtomicPresentationMutationTarget(*document());
            }
        });
        EXPECT_FALSE(application.closeDocument(name.c_str()));
        ASSERT_EQ(application.getDocument(name.c_str()), document());
        EXPECT_EQ(application.collaborationRegistry().identity(*document()), identity);
    }
    EXPECT_TRUE(application.closeDocument(name.c_str()));
    EXPECT_EQ(application.getDocument(name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusesWhileOneDocumentIsAlreadyClosing)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    bool observerRan = false;
    fastsignals::scoped_connection observer = application.signalDeleteDocument.connect(
        [&](const App::Document& closing) {
            if (&closing != document()) {
                return;
            }
            observerRan = true;
            const auto firstClosing = application.collaborationRegistry().identity(firstIdentity.instanceId);
            ASSERT_TRUE(firstClosing);
            EXPECT_EQ(firstClosing->state, App::DocumentLifecycleState::Closing);
            EXPECT_FALSE(application.closeAllDocuments());
            ASSERT_EQ(application.getDocument(later.name.c_str()), later.document);
            EXPECT_EQ(application.collaborationRegistry().identity(*later.document), laterIdentity);
        });
    EXPECT_TRUE(application.closeDocument(firstName.c_str()));
    observer.disconnect();
    EXPECT_TRUE(observerRan);
    ASSERT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_TRUE(application.closeAllDocuments());
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusalPreservesBothDocumentLanes)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    ASSERT_LT(firstName, later.name);
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);

    {
        // Use the ordinary property-link access pin: it owns a real
        // LifecyclePin on this thread and makes only the later admission fail.
        auto gate = App::propertyLinkLifetimeGate(later.document->collaborationService()).lock();
        ASSERT_TRUE(gate);
        auto pin = App::propertyLinkPinLifetimeGate(gate);
        ASSERT_TRUE(pin);
        EXPECT_FALSE(App::GetApplication().closeAllDocuments());
        ASSERT_EQ(App::GetApplication().getDocument(firstName.c_str()), document());
        ASSERT_EQ(App::GetApplication().getDocument(later.name.c_str()), later.document);
        EXPECT_EQ(App::GetApplication().collaborationRegistry().identity(*document()), firstIdentity);
        EXPECT_EQ(App::GetApplication().collaborationRegistry().identity(*later.document), laterIdentity);

        // Rollback reopens both lanes even before the later pin is released.
        for (auto* doc : {document(), later.document}) {
            auto* lane = doc->executionLane();
            ASSERT_NE(lane, nullptr);
            auto future = lane->postToOwner([] { return 42; });
            ASSERT_EQ(future.wait_for(tests::scaledTimeout(std::chrono::seconds(5))), std::future_status::ready);
            EXPECT_EQ(future.get(), 42);
        }
    }

    EXPECT_TRUE(App::GetApplication().closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, lifetimeHandleReacquiresOnlyExactLiveIdentity)
{
    auto& application = App::GetApplication();
    const auto handles = App::Internal::DocumentLifetimeHandle::snapshot(application);
    const auto handle = std::find_if(handles.begin(), handles.end(), [&](const auto& candidate) {
        return candidate.name() == document()->getName();
    });
    ASSERT_NE(handle, handles.end());
    auto access = handle->admit();
    ASSERT_TRUE(access);
    EXPECT_EQ(access->document(), document());
    const auto identity = access->identity();
    access.reset();
    auto same = handle->admit(identity);
    ASSERT_TRUE(same);
    EXPECT_EQ(same->document(), document());
    same.reset();
    auto wrong = identity;
    ++wrong.lifecycleEpoch;
    EXPECT_FALSE(handle->admit(wrong));

    auto gate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    auto unavailable = handle->admit(identity);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    EXPECT_FALSE(unavailable);
    EXPECT_TRUE(handle->admit(identity));
}

TEST_F(DocumentCollaborationBoundaryTest, lifetimeLookupSelectsByNameAndActiveDocument)
{
    using Handle = App::Internal::DocumentLifetimeHandle;
    auto& application = App::GetApplication();
    const std::string firstName = document()->getName();
    EXPECT_FALSE(Handle::lookup(application, ""));
    EXPECT_FALSE(Handle::lookup(application, "lifetimeLookupMissingDocument"));

    ScopedApplicationDocument other("lifetimeLookupOther");
    ASSERT_NE(other.document, nullptr);
    ASSERT_NE(other.document, document());
    auto firstGate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    auto otherGate = App::propertyLinkLifetimeGate(other.document->collaborationService()).lock();
    ASSERT_TRUE(firstGate && otherGate);

    application.setActiveDocument(other.document);
    EXPECT_EQ(application.getActiveDocument(), other.document);
    auto byName = Handle::lookup(application, firstName);
    ASSERT_TRUE(byName);
    EXPECT_EQ(byName->name(), firstName);
    if (auto access = byName->admit()) {
        EXPECT_EQ(access->document(), document());
    }
    else {
        ADD_FAILURE() << "expected name lookup handle to admit first document";
    }

    auto active = Handle::active(application);
    ASSERT_TRUE(active);
    EXPECT_EQ(active->name(), other.name);
    if (auto access = active->admit()) {
        EXPECT_EQ(access->document(), other.document);
    }
    else {
        ADD_FAILURE() << "expected active handle to admit active document";
    }

    auto otherHandle = Handle::lookup(application, other.name);
    ASSERT_TRUE(otherHandle);
    EXPECT_EQ(otherHandle->name(), other.name);

    application.setActiveDocument(document());
    auto switched = Handle::active(application);
    ASSERT_TRUE(switched);
    EXPECT_EQ(switched->name(), firstName);

    application.setActiveDocument("");
    EXPECT_EQ(application.getActiveDocument(), nullptr);
    EXPECT_FALSE(Handle::active(application));
    ASSERT_TRUE(Handle::lookup(application, firstName));

    application.setActiveDocument(firstName.c_str());
    EXPECT_EQ(application.getActiveDocument(), document());
    auto restored = Handle::active(application);
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->name(), firstName);
    for (const auto& gate : {firstGate, otherGate}) {
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->activeAccesses, 0u);
    }
}

TEST_F(DocumentCollaborationBoundaryTest, lifetimeLookupAdmissionSealsAndExactEpoch)
{
    using Handle = App::Internal::DocumentLifetimeHandle;
    auto& application = App::GetApplication();
    const std::string name = document()->getName();
    auto handle = Handle::lookup(application, name);
    ASSERT_TRUE(handle);
    auto gate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    ASSERT_TRUE(gate);
    auto activeCount = [&] {
        std::lock_guard lock(gate->mutex);
        return gate->activeAccesses;
    };

    auto access = handle->admit();
    ASSERT_TRUE(access);
    EXPECT_EQ(access->document(), document());
    const auto oldIdentity = access->identity();
    EXPECT_EQ(activeCount(), 1u);
    access.reset();
    EXPECT_EQ(activeCount(), 0u);
    ASSERT_TRUE(handle->admit(oldIdentity));

    const auto advanced = application.advanceDocumentCollaborationEpoch(
        *document(), App::RecoverySnapshotSaveOptions {}, "Epoch advance for lifetime lookup");
    EXPECT_EQ(advanced.instanceId, oldIdentity.instanceId);
    EXPECT_NE(advanced.lifecycleEpoch, oldIdentity.lifecycleEpoch);
    EXPECT_FALSE(handle->admit(oldIdentity));
    EXPECT_EQ(activeCount(), 0u);
    auto afterAdvance = handle->admit(advanced);
    ASSERT_TRUE(afterAdvance);
    EXPECT_EQ(afterAdvance->document(), document());
    afterAdvance.reset();
    EXPECT_EQ(activeCount(), 0u);

    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    auto sealedHandle = Handle::lookup(application, name);
    ASSERT_TRUE(sealedHandle);
    EXPECT_EQ(sealedHandle->name(), name);
    EXPECT_FALSE(sealedHandle->admit());
    EXPECT_FALSE(sealedHandle->admit(advanced));
    auto sealedActive = Handle::active(application);
    ASSERT_TRUE(sealedActive);
    EXPECT_EQ(sealedActive->name(), name);
    EXPECT_FALSE(sealedActive->admit(advanced));
    EXPECT_EQ(activeCount(), 0u);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    ASSERT_TRUE(handle->admit(advanced));
    EXPECT_EQ(activeCount(), 0u);
}

TEST_F(DocumentCollaborationBoundaryTest, lifetimeLookupOwnsNameAcrossCloseAndReplacement)
{
    using Handle = App::Internal::DocumentLifetimeHandle;
    auto& application = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name = application.getUniqueDocumentName("lifetimeLookupReplaced");
    auto closeGuard = [&](App::Document* target) {
        return qScopeGuard([&, target] {
            if (application.getDocument(name.c_str()) == target) {
                application.closeDocument(name.c_str());
            }
        });
    };

    auto* first = application.newDocument(name.c_str(), "first", flags);
    ASSERT_NE(first, nullptr);
    auto closeFirst = closeGuard(first);
    auto firstHandle = Handle::lookup(application, name);
    ASSERT_TRUE(firstHandle);
    EXPECT_EQ(firstHandle->name(), name);
    EXPECT_NE(firstHandle->name().c_str(), application.getDocumentName(first));
    auto firstAdmission = firstHandle->admit();
    ASSERT_TRUE(firstAdmission);
    const auto firstIdentity = firstAdmission->identity();
    auto firstGate = App::propertyLinkLifetimeGate(first->collaborationService()).lock();
    ASSERT_TRUE(firstGate);
    firstAdmission.reset();

    ASSERT_TRUE(application.closeDocument(name.c_str()));
    closeFirst.dismiss();
    EXPECT_EQ(firstHandle->name(), name);
    EXPECT_FALSE(firstHandle->admit());
    EXPECT_FALSE(firstHandle->admit(firstIdentity));
    EXPECT_EQ(application.getDocument(name.c_str()), nullptr);
    EXPECT_FALSE(Handle::lookup(application, name));
    EXPECT_FALSE(Handle::active(application));
    EXPECT_TRUE(Handle::lookup(application, document()->getName()));

    auto* second = application.newDocument(name.c_str(), "second", flags);
    ASSERT_NE(second, nullptr);
    auto closeSecond = closeGuard(second);
    EXPECT_EQ(second->getName(), name);
    auto secondHandle = Handle::lookup(application, name);
    ASSERT_TRUE(secondHandle);
    EXPECT_EQ(secondHandle->name(), name);
    auto secondAdmission = secondHandle->admit();
    ASSERT_TRUE(secondAdmission);
    EXPECT_EQ(secondAdmission->document(), second);
    EXPECT_NE(secondAdmission->identity().instanceId, firstIdentity.instanceId);
    auto secondGate = App::propertyLinkLifetimeGate(second->collaborationService()).lock();
    ASSERT_TRUE(secondGate);
    EXPECT_NE(secondGate.get(), firstGate.get());
    EXPECT_FALSE(firstHandle->admit());
    EXPECT_FALSE(firstHandle->admit(firstIdentity));
    EXPECT_FALSE(secondHandle->admit(firstIdentity));
    auto activeHandle = Handle::active(application);
    ASSERT_TRUE(activeHandle);
    EXPECT_EQ(activeHandle->name(), name);
    if (auto activeAdmission = activeHandle->admit()) {
        EXPECT_EQ(activeAdmission->document(), second);
    }
    else {
        ADD_FAILURE() << "expected active handle to admit replacement document";
    }
    secondAdmission.reset();

    application.setActiveDocument(document());
    ASSERT_TRUE(application.closeDocument(name.c_str()));
    closeSecond.dismiss();
    auto survivingActive = Handle::active(application);
    ASSERT_TRUE(survivingActive);
    EXPECT_EQ(survivingActive->name(), document()->getName());
    for (const auto& gate : {firstGate, secondGate}) {
        std::lock_guard lock(gate->mutex);
        EXPECT_EQ(gate->activeAccesses, 0u);
        EXPECT_TRUE(gate->sealed);
    }
}


TEST_F(DocumentCollaborationBoundaryTest, pythonLookupsRequireLiveAdmissions)
{
    auto& application = App::GetApplication();
    const std::string fixtureName = document()->getName();

    application.setActiveDocument(document());
    auto active = pythonActiveDocumentLookup();
    ASSERT_TRUE(active.ok);
    EXPECT_FALSE(active.isNone);
    EXPECT_EQ(active.value, fixtureName);

    auto named = pythonNamedLookup("getDocument", fixtureName);
    ASSERT_TRUE(named.ok);
    EXPECT_EQ(named.value, fixtureName);

    auto missing = pythonNamedLookup("getDocument", "pythonLookupMissing1043");
    EXPECT_FALSE(missing.ok);
    EXPECT_EQ(missing.errorType, "NameError");

    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    auto noActive = pythonActiveDocumentLookup();
    ASSERT_TRUE(noActive.ok);
    EXPECT_TRUE(noActive.isNone);

    ScopedApplicationDocument sealed("aaPythonLookupSealed1043");
    ASSERT_NE(sealed.document, nullptr);
    application.setActiveDocument(sealed.document);
    ASSERT_EQ(application.getActiveDocument(), sealed.document);
    auto gate = App::propertyLinkLifetimeGate(sealed.document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    auto unseal = qScopeGuard([&] {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    });
    auto sealedActive = pythonActiveDocumentLookup();
    ASSERT_TRUE(sealedActive.ok);
    EXPECT_TRUE(sealedActive.isNone);
    auto sealedNamed = pythonNamedLookup("getDocument", sealed.name);
    EXPECT_FALSE(sealedNamed.ok);
    EXPECT_EQ(sealedNamed.errorType, "NameError");
    for (bool sort : {false, true}) {
        auto result = pythonListDocumentsLookup(sort);
        ASSERT_TRUE(result.ok);
        EXPECT_NE(std::find(result.keys.begin(), result.keys.end(), fixtureName),
                  result.keys.end());
        EXPECT_EQ(std::find(result.keys.begin(), result.keys.end(), sealed.name),
                  result.keys.end());
    }
}

TEST_F(DocumentCollaborationBoundaryTest, pythonListDocumentsPreservesBothOrders)
{
    auto& application = App::GetApplication();
    ScopedTemporaryDirectory temporary("pythonListOrder1043");
    ScopedApplicationDocument owner("pythonListAlpha1043");
    ScopedApplicationDocument target("pythonListZulu1043");
    ASSERT_NE(owner.document, nullptr);
    ASSERT_NE(target.document, nullptr);
    auto* ownerObject = owner.document->addObject("App::FeatureTest", "Owner1043");
    auto* targetObject = target.document->addObject("App::FeatureTest", "Target1043");
    ASSERT_NE(ownerObject, nullptr);
    ASSERT_NE(targetObject, nullptr);
    const std::string ownerPath = (temporary.path / "owner.FCStd").string();
    const std::string targetPath = (temporary.path / "target.FCStd").string();
    ASSERT_EQ(owner.document->saveAsWithOutcome(ownerPath.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    ASSERT_EQ(target.document->saveAsWithOutcome(targetPath.c_str()).disposition,
              App::DocumentSaveDisposition::Written);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        ownerObject->addDynamicProperty("App::PropertyXLink", "ExternalTarget1043"));
    ASSERT_NE(link, nullptr);
    link->setValue(targetObject);
    ASSERT_EQ(link->getValue(), targetObject);

    auto defaultList = pythonListDocumentsLookup(false);
    ASSERT_TRUE(defaultList.ok);
    std::vector<std::string> expectedDefault;
    for (auto* current : application.getDocuments()) {
        expectedDefault.push_back(current->getName());
    }
    std::sort(expectedDefault.begin(), expectedDefault.end());
    EXPECT_EQ(defaultList.keys, expectedDefault);

    auto sortedList = pythonListDocumentsLookup(true);
    ASSERT_TRUE(sortedList.ok);
    EXPECT_EQ(std::set<std::string>(sortedList.keys.begin(), sortedList.keys.end()),
              std::set<std::string>(expectedDefault.begin(), expectedDefault.end()));
    auto ownerPosition = std::find(sortedList.keys.begin(), sortedList.keys.end(), owner.name);
    auto targetPosition = std::find(sortedList.keys.begin(), sortedList.keys.end(), target.name);
    ASSERT_NE(ownerPosition, sortedList.keys.end());
    ASSERT_NE(targetPosition, sortedList.keys.end());
    EXPECT_LT(
        std::distance(sortedList.keys.begin(), targetPosition),
        std::distance(sortedList.keys.begin(), ownerPosition));
    EXPECT_NE(sortedList.keys, defaultList.keys);
}

TEST_F(DocumentCollaborationBoundaryTest, pythonLookupsRefuseCloseWhileAdmittedForWrapperCreation)
{
    auto& application = App::GetApplication();
    const std::string fixtureName = document()->getName();

    {
        ScopedApplicationDocument target("aaPythonActiveAdmission1043");
        ASSERT_NE(target.document, nullptr);
        application.setActiveDocument(target.document);
        bool fired = false;
        bool closeResult = true;
        PythonLookupResult result;
        {
            AdmissionHook hook([&] {
                fired = true;
                closeResult = application.closeDocument(target.name.c_str());
            });
            result = pythonActiveDocumentLookup();
        }
        EXPECT_TRUE(fired);
        EXPECT_FALSE(closeResult);
        ASSERT_TRUE(result.ok);
        EXPECT_FALSE(result.isNone);
        EXPECT_EQ(result.value, target.name);
        EXPECT_EQ(application.getDocument(target.name.c_str()), target.document);
    }

    {
        ScopedApplicationDocument target("aaPythonNamedAdmission1043");
        ASSERT_NE(target.document, nullptr);
        bool fired = false;
        bool closeResult = true;
        PythonLookupResult result;
        {
            AdmissionHook hook([&] {
                fired = true;
                closeResult = application.closeDocument(target.name.c_str());
            });
            result = pythonNamedLookup("getDocument", target.name);
        }
        EXPECT_TRUE(fired);
        EXPECT_FALSE(closeResult);
        ASSERT_TRUE(result.ok);
        EXPECT_EQ(result.value, target.name);
        EXPECT_EQ(application.getDocument(target.name.c_str()), target.document);
    }

    {
        ScopedApplicationDocument target("aaPythonListAdmission1043");
        ASSERT_NE(target.document, nullptr);
        bool fired = false;
        bool closeResult = true;
        PythonLookupResult result;
        {
            AdmissionHook hook(
                [&] {
                    if (fired) {
                        return;
                    }
                    auto gate = App::propertyLinkLifetimeGate(
                                    target.document->collaborationService())
                                    .lock();
                    if (!gate) {
                        return;
                    }
                    {
                        std::lock_guard lock(gate->mutex);
                        if (gate->activeAccesses == 0) {
                            return;
                        }
                    }
                    fired = true;
                    closeResult = application.closeDocument(target.name.c_str());
                },
                true
            );
            result = pythonListDocumentsLookup(false);
        }
        EXPECT_TRUE(fired);
        EXPECT_FALSE(closeResult);
        ASSERT_TRUE(result.ok);
        EXPECT_NE(std::find(result.keys.begin(), result.keys.end(), target.name),
                  result.keys.end());
        EXPECT_NE(std::find(result.keys.begin(), result.keys.end(), fixtureName),
                  result.keys.end());
    }
}

TEST_F(DocumentCollaborationBoundaryTest, pythonListDocumentsSkipsDocumentsReplacedAfterEnumeration)
{
    auto& application = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string fixtureName = document()->getName();
    for (bool sort : {false, true}) {
        const std::string name = application.getUniqueDocumentName(
            sort ? "zzPythonListRemovedSorted1043" : "zzPythonListRemovedUnsorted1043");
        ASSERT_NE(application.newDocument(name.c_str(), "old", flags), nullptr);
        bool fired = false;
        bool closedOld = false;
        App::Document* replacement = nullptr;
        PythonLookupResult result;
        {
            AdmissionHook hook([&] {
                fired = true;
                closedOld = application.closeDocument(name.c_str());
                replacement = application.newDocument(name.c_str(), "new", flags);
            });
            result = pythonListDocumentsLookup(sort);
        }
        EXPECT_TRUE(fired);
        EXPECT_TRUE(closedOld);
        ASSERT_NE(replacement, nullptr);
        ASSERT_TRUE(result.ok);
        EXPECT_EQ(std::find(result.keys.begin(), result.keys.end(), name),
                  result.keys.end());
        EXPECT_NE(std::find(result.keys.begin(), result.keys.end(), fixtureName),
                  result.keys.end());
        EXPECT_EQ(application.getDocument(name.c_str()), replacement);
        if (application.getDocument(name.c_str())) {
            application.closeDocument(name.c_str());
        }
    }
}

TEST_F(DocumentCollaborationBoundaryTest, pythonCloseDocumentUsesOwnedName)
{
    auto& application = App::GetApplication();
    const std::string name = application.getUniqueDocumentName("pythonCloseOwnedName1043");
    ASSERT_NE(application.newDocument(name.c_str(), "owned name"), nullptr);
    auto missing = pythonNamedLookup("closeDocument", "pythonCloseMissingDocument1043");
    EXPECT_FALSE(missing.ok);
    EXPECT_EQ(missing.errorType, "NameError");
    auto closed = pythonNamedLookup("closeDocument", name);
    ASSERT_TRUE(closed.ok);
    EXPECT_EQ(application.getDocument(name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionDeliveryRechecksGenerationOnOwner)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionOwnerOther");
    ASSERT_NE(other.document, nullptr);
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    ManualOwnerDispatcher dispatcher;
    std::vector<std::string> signaled;
    fastsignals::scoped_connection connection = application.signalActiveDocument.connect(
        [&](const App::Document& activated) { signaled.push_back(activated.getName()); });
    {
        tests::ScopedMainThreadHooks hooks(
            &ManualOwnerDispatcher::isMain, &ManualOwnerDispatcher::invoke);
        std::thread worker;
        auto cleanup = qScopeGuard([&] {
            dispatcher.runAll();
            if (worker.joinable()) {
                worker.join();
            }
        });
        worker = std::thread([&] { application.setActiveDocument(document()); });
        ASSERT_TRUE(dispatcher.waitForPending());
        application.setActiveDocument(other.document);
        ASSERT_TRUE(dispatcher.runOne());
        worker.join();
    }
    EXPECT_EQ(signaled, std::vector<std::string> {other.name});
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionEmptyNameAndNullPublishPythonMirror)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionPythonOther");
    ASSERT_NE(other.document, nullptr);
    application.setActiveDocument(document());
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {document()->getName()});
    application.setActiveDocument("");
    EXPECT_EQ(application.getActiveDocument(), nullptr);
    EXPECT_FALSE(pythonActiveDocumentName().has_value());
    application.setActiveDocument(other.name.c_str());
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    EXPECT_EQ(application.getActiveDocument(), nullptr);
    EXPECT_FALSE(pythonActiveDocumentName().has_value());
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionReentrantSignalActivationSurvivesPythonMirror)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionReentrantOther");
    ASSERT_NE(other.document, nullptr);
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    bool reentrantSignalRan = false;
    fastsignals::scoped_connection connection = application.signalActiveDocument.connect(
        [&](const App::Document& activated) {
            if (&activated != document()) {
                return;
            }
            reentrantSignalRan = true;
            application.setActiveDocument(other.document);
            EXPECT_EQ(application.getActiveDocument(), other.document);
            EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
        });
    application.setActiveDocument(document());
    EXPECT_TRUE(reentrantSignalRan);
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionSurvivesCloseResetWithConcurrentAndReentrantActivation)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionCloseOther");
    ASSERT_NE(other.document, nullptr);
    application.setActiveDocument(document());
    bool reentrantActivated = false;
    std::optional<std::string> pythonDuringCallback;
    {
        fastsignals::scoped_connection connection = application.signalDeleteDocument.connect(
            [&](const App::Document& closing) {
                if (&closing != document()) {
                    return;
                }
                reentrantActivated = true;
                application.setActiveDocument(other.document);
                pythonDuringCallback = pythonActiveDocumentName();
            });
        const std::string name = document()->getName();
        ASSERT_TRUE(application.closeDocument(name.c_str()));
    }
    EXPECT_TRUE(reentrantActivated);
    EXPECT_EQ(pythonDuringCallback, std::optional<std::string> {other.name});
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});

    ScopedApplicationDocument closing("activeSelectionClosing");
    ASSERT_NE(closing.document, nullptr);
    application.setActiveDocument(closing.document);
    std::promise<void> paused;
    std::promise<void> resume;
    auto pausedFuture = paused.get_future();
    auto resumeFuture = resume.get_future();
    bool pausedCallback = false;
    bool closed = false;
    fastsignals::scoped_connection connection = application.signalDeleteDocument.connect(
        [&](const App::Document& deleted) {
            if (&deleted != closing.document) {
                return;
            }
            pausedCallback = true;
            paused.set_value();
            resumeFuture.wait();
        });
    std::thread closer([&] { closed = application.closeDocument(closing.name.c_str()); });
    bool resumed = false;
    auto releaseCloser = qScopeGuard([&] {
        if (!resumed) {
            resumed = true;
            resume.set_value();
        }
        if (closer.joinable()) {
            closer.join();
        }
    });
    ASSERT_EQ(pausedFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5))),
              std::future_status::ready);
    EXPECT_TRUE(pausedCallback);
    application.setActiveDocument(other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
    resumed = true;
    resume.set_value();
    closer.join();
    EXPECT_TRUE(closed);
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
    connection.disconnect();

    ScopedApplicationDocument activeClosing("activeSelectionActiveClosing");
    ASSERT_NE(activeClosing.document, nullptr);
    application.setActiveDocument(activeClosing.document);
    ASSERT_TRUE(application.closeDocument(activeClosing.name.c_str()));
    EXPECT_EQ(application.getActiveDocument(), nullptr);
    EXPECT_FALSE(pythonActiveDocumentName().has_value());
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionRejectsSealedTargetAndSkipsSealedDelivery)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionSealedOther");
    ASSERT_NE(other.document, nullptr);
    application.setActiveDocument(other.document);
    auto gate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    ASSERT_TRUE(gate);
    const auto setSealed = [&](bool sealed) {
        std::lock_guard lock(gate->mutex);
        gate->sealed = sealed;
        gate->changed.notify_all();
    };
    setSealed(true);
    auto unseal = qScopeGuard([&] { setSealed(false); });
    const std::string name = document()->getName();
    EXPECT_THROW(application.setActiveDocument(name.c_str()), Base::RuntimeError);
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});
    application.setActiveDocument(document());
    EXPECT_EQ(application.getActiveDocument(), other.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {other.name});

    setSealed(false);
    application.setActiveDocument(static_cast<App::Document*>(nullptr));
    ManualOwnerDispatcher dispatcher;
    std::vector<std::string> signaled;
    fastsignals::scoped_connection connection = application.signalActiveDocument.connect(
        [&](const App::Document& activated) { signaled.push_back(activated.getName()); });
    {
        tests::ScopedMainThreadHooks hooks(
            &ManualOwnerDispatcher::isMain, &ManualOwnerDispatcher::invoke);
        std::thread worker;
        auto cleanup = qScopeGuard([&] {
            dispatcher.runAll();
            if (worker.joinable()) {
                worker.join();
            }
        });
        worker = std::thread([&] { application.setActiveDocument(document()); });
        ASSERT_TRUE(dispatcher.waitForPending());
        setSealed(true);
        EXPECT_TRUE(dispatcher.runOne());
        worker.join();
    }
    connection.disconnect();
    EXPECT_TRUE(signaled.empty());
    EXPECT_EQ(application.getActiveDocument(), document());
    EXPECT_FALSE(pythonActiveDocumentName().has_value());
}

TEST_F(DocumentCollaborationBoundaryTest, activeSelectionDeliveryReleasesGilWhileWaitingForLock)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument other("activeSelectionHeadlessOther");
    ASSERT_NE(other.document, nullptr);

    const auto oldStyle = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT({
        using namespace std::chrono_literals;
        if (!Py_IsInitialized() || App::MainThreadSignalConfig::hasHooks() || PyGILState_Check()) {
            std::_Exit(92);
        }

        std::mutex watchdogMutex;
        std::condition_variable watchdogChanged;
        bool finished = false;
        std::thread watchdog([&] {
            std::unique_lock lock(watchdogMutex);
            if (!watchdogChanged.wait_for(lock, tests::scaledTimeout(20s), [&] { return finished; })) {
                std::_Exit(91);
            }
        });

        application.setActiveDocument(static_cast<App::Document*>(nullptr));
        std::mutex mutex;
        std::condition_variable changed;
        bool observerEntered = false;
        bool allowObserverGil = false;
        bool observerAcquiredGil = false;
        std::vector<std::string> events;
        fastsignals::scoped_connection connection = application.signalActiveDocument.connect(
            [&](const App::Document& activated) {
                std::unique_lock lock(mutex);
                if (&activated != document()) {
                    events.push_back(activated.getName());
                    return;
                }
                events.emplace_back("worker-start");
                observerEntered = true;
                changed.notify_all();
                changed.wait(lock, [&] { return allowObserverGil; });
                lock.unlock();
                {
                    Base::PyGILStateLocker gil;
                    if (!PyGILState_Check()) {
                        std::_Exit(93);
                    }
                }
                {
                    std::lock_guard doneLock(mutex);
                    events.emplace_back("worker-end");
                    observerAcquiredGil = true;
                    changed.notify_all();
                }
            });

        std::thread worker([&] { application.setActiveDocument(document()); });
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return observerEntered; });
        }

        PyGILState_STATE gilState = PyGILState_Ensure();
        if (!PyGILState_Check()) {
            std::_Exit(94);
        }
        {
            std::lock_guard lock(mutex);
            allowObserverGil = true;
            changed.notify_all();
        }
        PyObject* module = PyImport_ImportModule("FreeCAD");
        if (!module) {
            PyErr_Clear();
            PyGILState_Release(gilState);
            std::_Exit(95);
        }
        PyObject* result =
            PyObject_CallMethod(module, "setActiveDocument", "s", other.name.c_str());
        const bool callOk = result != nullptr;
        if (!callOk) {
            PyErr_Clear();
        }
        Py_XDECREF(result);
        Py_DECREF(module);
        PyGILState_Release(gilState);
        if (!callOk) {
            std::_Exit(96);
        }

        worker.join();
        if (!observerAcquiredGil) {
            std::_Exit(97);
        }
        if (application.getActiveDocument() != other.document) {
            std::_Exit(98);
        }
        std::optional<std::string> activeName;
        {
            Base::PyGILStateLocker gil;
            Py::Object active = Py::Module("FreeCAD").getAttr("ActiveDocument");
            if (!active.isNone()) {
                activeName = Py::String(active.getAttr("Name")).as_std_string();
            }
        }
        if (!activeName || *activeName != other.name) {
            std::_Exit(99);
        }
        {
            std::vector<std::string> expected;
            expected.emplace_back("worker-start");
            expected.emplace_back("worker-end");
            expected.emplace_back(other.name);
            std::lock_guard lock(mutex);
            if (events != expected) {
                std::_Exit(100);
            }
        }
        {
            std::lock_guard lock(watchdogMutex);
            finished = true;
        }
        watchdogChanged.notify_all();
        watchdog.join();
        std::_Exit(0);
    }, ::testing::ExitedWithCode(0), "");
    GTEST_FLAG_SET(death_test_style, oldStyle);
}

TEST_F(DocumentCollaborationBoundaryTest, newDocumentSignalsKeepNewThenRestoredActiveOrder)
{
    auto& application = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;
    std::vector<std::string> events;
    fastsignals::scoped_connection newConnection = application.signalNewDocument.connect(
        [&](const App::Document& created, bool) {
            events.push_back(std::string("new:") + created.getName());
        });
    fastsignals::scoped_connection activeConnection = application.signalActiveDocument.connect(
        [&](const App::Document& activated) {
            events.push_back(std::string("active:") + activated.getName());
        });
    application.setActiveDocument(document());
    events.clear();

    App::DocumentInitFlags temporaryFlags = flags;
    temporaryFlags.temporary = true;
    const std::string temporaryName =
        application.getUniqueDocumentName("newDocumentSignalOrderTemporary", true);
    auto* temporary =
        application.newDocument(temporaryName.c_str(), "Signal order temporary", temporaryFlags);
    ASSERT_NE(temporary, nullptr);
    EXPECT_EQ(events, (std::vector<std::string> {
                          std::string("new:") + temporaryName,
                          std::string("active:") + document()->getName(),
                      }));
    EXPECT_EQ(application.getActiveDocument(), document());
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {document()->getName()});
    ASSERT_TRUE(application.closeDocument(temporaryName.c_str()));
    events.clear();

    const std::string permanentName =
        application.getUniqueDocumentName("newDocumentSignalOrderPermanent");
    auto* permanent =
        application.newDocument(permanentName.c_str(), "Signal order permanent", flags);
    ASSERT_NE(permanent, nullptr);
    EXPECT_EQ(events, std::vector<std::string> {std::string("new:") + permanentName});
    EXPECT_EQ(application.getActiveDocument(), permanent);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {permanentName});
    ASSERT_TRUE(application.closeDocument(permanentName.c_str()));
    EXPECT_EQ(application.getActiveDocument(), nullptr);
    events.clear();

    const std::string noPriorName =
        application.getUniqueDocumentName("newDocumentSignalOrderNoPrior", true);
    auto* noPrior =
        application.newDocument(noPriorName.c_str(), "Signal order no prior", temporaryFlags);
    ASSERT_NE(noPrior, nullptr);
    EXPECT_EQ(events, std::vector<std::string> {std::string("new:") + noPriorName});
    EXPECT_EQ(application.getActiveDocument(), noPrior);
    ASSERT_TRUE(application.closeDocument(noPriorName.c_str()));
    EXPECT_EQ(application.getActiveDocument(), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, newDocumentTemporaryKeepsObserverSelection)
{
    auto& application = App::GetApplication();
    ScopedApplicationDocument third("newDocumentObserverThird");
    ASSERT_NE(third.document, nullptr);
    application.setActiveDocument(document());
    App::DocumentInitFlags flags;
    flags.createView = false;
    flags.temporary = true;
    const std::string temporaryName =
        application.getUniqueDocumentName("newDocumentObserverSelected", true);
    bool observerSelectedThird = false;
    fastsignals::scoped_connection connection = application.signalNewDocument.connect(
        [&](const App::Document& created, bool) {
            if (created.getName() != temporaryName) {
                return;
            }
            application.setActiveDocument(third.document);
            observerSelectedThird = true;
        });
    auto* created =
        application.newDocument(temporaryName.c_str(), "Observer selection", flags);
    connection.disconnect();
    ASSERT_NE(created, nullptr);
    EXPECT_TRUE(observerSelectedThird);
    EXPECT_EQ(application.getDocument(temporaryName.c_str()), created);
    EXPECT_EQ(application.getActiveDocument(), third.document);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {third.name});
    EXPECT_TRUE(application.closeDocument(temporaryName.c_str()));
}

TEST_F(DocumentCollaborationBoundaryTest, newDocumentTemporarySkipsClosedPreviousActive)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    App::Document* prior = document();
    const std::string priorName = prior->getName();
    ASSERT_EQ(application.getActiveDocument(), prior);
    bool priorClosed = false;
    bool preDeleteSawDocument = false;
    fastsignals::scoped_connection deleted = application.signalDeleteDocument.connect(
        [&](const App::Document& closing) {
            if (&closing != prior) {
                return;
            }
            preDeleteSawDocument = application.getDocument(priorName.c_str()) == prior;
        });
    const std::string temporaryName =
        application.getUniqueDocumentName("newDocumentClosedPrevious", true);
    fastsignals::scoped_connection createdConnection = application.signalNewDocument.connect(
        [&](const App::Document& created, bool) {
            if (created.getName() != temporaryName) {
                return;
            }
            // AddressSanitizer replaces the allocator: mallopt() does nothing there,
            // and it already reports every use of released memory itself.
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__)
            ASSERT_NE(mallopt(M_PERTURB, 165), 0);
#endif
            priorClosed = application.closeDocument(priorName.c_str());
        });
    App::DocumentInitFlags flags;
    flags.createView = false;
    flags.temporary = true;
    auto* created =
        application.newDocument(temporaryName.c_str(), "Closed previous", flags);
    createdConnection.disconnect();
    deleted.disconnect();
    ASSERT_NE(created, nullptr);
    EXPECT_TRUE(priorClosed);
    EXPECT_TRUE(preDeleteSawDocument);
    EXPECT_EQ(application.getDocument(priorName.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(temporaryName.c_str()), created);
    EXPECT_EQ(application.getActiveDocument(), created);
    EXPECT_EQ(pythonActiveDocumentName(), std::optional<std::string> {temporaryName});
    ASSERT_TRUE(application.closeDocument(temporaryName.c_str()));
    EXPECT_EQ(application.getActiveDocument(), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, newDocumentCloseDuringCreationIsRefusedUntilDelivery)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name = application.getUniqueDocumentName("newDocumentQueuedClose");
    ManualOwnerDispatcher dispatcher;
    bool sawNewDocument = false;
    bool activeDuringNewDocument = false;
    std::string pythonDuringNewDocument;
    CreationPublicationGate gate;
    creationPublicationGate = &gate;
    App::Internal::setDocumentRegistrationTestHook(&pauseBeforeDocumentPublication);
    App::Document* created = nullptr;
    std::thread worker;
    bool joined = false;
    auto keepWorkerReleasable = qScopeGuard([&] {
        creationPublicationGate = nullptr;
        App::Internal::setDocumentRegistrationTestHook(nullptr);
        {
            std::lock_guard lock(gate.mutex);
            gate.release = true;
        }
        gate.changed.notify_all();
        dispatcher.runAll();
        if (!joined && worker.joinable()) {
            worker.join();
        }
    });
    worker = std::thread([&] {
        created = application.newDocument(name.c_str(), "Queued creation", flags);
    });
    {
        std::unique_lock lock(gate.mutex);
        ASSERT_TRUE(gate.changed.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(5)),
            [&] { return gate.reached; }));
    }
    {
        tests::ScopedMainThreadHooks hooks(
            &ManualOwnerDispatcher::isMain, &ManualOwnerDispatcher::invoke);
        fastsignals::scoped_connection newConnection = application.signalNewDocument.connect(
            [&](const App::Document& createdDocument, bool) {
                if (createdDocument.getName() != name) {
                    return;
                }
                sawNewDocument = true;
                activeDuringNewDocument = application.getActiveDocument() == &createdDocument;
                pythonDuringNewDocument =
                    pythonActiveDocumentName().value_or(std::string {});
            });
        {
            std::lock_guard lock(gate.mutex);
            gate.release = true;
        }
        gate.changed.notify_all();
        ASSERT_TRUE(dispatcher.waitForPending());
        const bool closed = application.closeDocument(name.c_str());
        EXPECT_FALSE(closed);
        if (closed) {
            std::_Exit(2);
        }
        EXPECT_NE(application.getDocument(name.c_str()), nullptr);
        ASSERT_TRUE(dispatcher.runOne());
        ASSERT_TRUE(dispatcher.waitForPending());
        ASSERT_TRUE(dispatcher.runOne());
        worker.join();
        joined = true;
    }
    keepWorkerReleasable.dismiss();
    creationPublicationGate = nullptr;
    App::Internal::setDocumentRegistrationTestHook(nullptr);
    ASSERT_NE(created, nullptr);
    EXPECT_EQ(application.getDocument(name.c_str()), created);
    EXPECT_EQ(application.getActiveDocument(), created);
    EXPECT_TRUE(sawNewDocument);
    EXPECT_TRUE(activeDuringNewDocument);
    EXPECT_EQ(pythonDuringNewDocument, name);
    bool preDeleteSawDocument = false;
    fastsignals::scoped_connection deleted = application.signalDeleteDocument.connect(
        [&](const App::Document& closing) {
            if (closing.getName() != name) {
                return;
            }
            preDeleteSawDocument = application.getDocument(name.c_str()) == &closing;
        });
    ASSERT_TRUE(application.closeDocument(name.c_str()));
    deleted.disconnect();
    EXPECT_TRUE(preDeleteSawDocument);
    EXPECT_EQ(application.getDocument(name.c_str()), nullptr);

    bool observerRan = false;
    bool observerCloseAccepted = false;
    bool observerSawMapEntry = false;
    const std::string observedName =
        application.getUniqueDocumentName("newDocumentObserverClose");
    fastsignals::scoped_connection observer = application.signalNewDocument.connect(
        [&](const App::Document& observed, bool) {
            if (observed.getName() != observedName) {
                return;
            }
            observerRan = true;
            observerCloseAccepted = application.closeDocument(observedName.c_str());
            observerSawMapEntry = application.getDocument(observedName.c_str()) == &observed;
        });
    auto* watched = application.newDocument(observedName.c_str(), "Observer close", flags);
    observer.disconnect();
    ASSERT_NE(watched, nullptr);
    EXPECT_TRUE(observerRan);
    EXPECT_FALSE(observerCloseAccepted);
    EXPECT_TRUE(observerSawMapEntry);
    EXPECT_EQ(application.getDocument(observedName.c_str()), watched);
    EXPECT_TRUE(application.closeDocument(observedName.c_str()));
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllPinsEveryDocumentDuringPreflightCallbacks)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllPinned");
    ASSERT_NE(later.document, nullptr);
    auto firstGate = App::propertyLinkLifetimeGate(document()->collaborationService()).lock();
    auto laterGate = App::propertyLinkLifetimeGate(later.document->collaborationService()).lock();
    ASSERT_TRUE(firstGate);
    ASSERT_TRUE(laterGate);
    // Force a safe refusal on both base and head after the callbacks.
    auto blocker = App::propertyLinkPinLifetimeGate(laterGate);
    ASSERT_TRUE(blocker);
    bool callbackCalled = false;
    bool allPinned = true;
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document&) {
                    callbackCalled = true;
                    std::scoped_lock lock(firstGate->mutex, laterGate->mutex);
                    allPinned = allPinned && firstGate->activeAccesses > 0
                        && laterGate->activeAccesses > 1;
                });
        EXPECT_FALSE(application.closeAllDocuments());
    }
    EXPECT_TRUE(callbackCalled);
    EXPECT_TRUE(allPinned);
    blocker.reset();
    EXPECT_TRUE(application.closeAllDocuments());
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusesUnavailableLifetimeGate)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllUnavailable");
    ASSERT_NE(later.document, nullptr);
    auto gate = App::propertyLinkLifetimeGate(later.document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    // Keep an existing admission so the unmodified batch path also refuses
    // without deleting any document when run against this regression test.
    auto held = App::propertyLinkPinLifetimeGate(gate);
    ASSERT_TRUE(held);
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = true;
    }
    bool callbackCalled = false;
    bool closed = false;
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document&) { callbackCalled = true; });
        closed = application.closeAllDocuments();
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    held.reset();
    EXPECT_FALSE(closed);
    EXPECT_FALSE(callbackCalled);
    EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_TRUE(application.closeAllDocuments());
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusesGateSealedDuringPreflightCallbacks)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllSealedDuringCallback");
    ASSERT_NE(later.document, nullptr);
    auto gate = App::propertyLinkLifetimeGate(later.document->collaborationService()).lock();
    ASSERT_TRUE(gate);
    bool callbackCalled = false;
    bool closed = false;
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document&) {
                    callbackCalled = true;
                    std::lock_guard lock(gate->mutex);
                    gate->sealed = true;
                });
        closed = application.closeAllDocuments();
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->sealed = false;
        gate->changed.notify_all();
    }
    EXPECT_TRUE(callbackCalled);
    EXPECT_FALSE(closed);
    EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_TRUE(application.closeAllDocuments());
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusesBusySerializationAfterPreflight)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllBusySerialization");
    ASSERT_NE(later.document, nullptr);
    std::promise<void> acquired;
    std::promise<void> release;
    auto ready = acquired.get_future();
    auto releaseSignal = release.get_future();
    std::thread owner;
    bool callbackCalled = false;
    bool closed = false;
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document& observed) {
                    if (&observed != later.document || callbackCalled) {
                        return;
                    }
                    callbackCalled = true;
                    owner = std::thread([&] {
                        std::lock_guard lock(
                            App::Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(
                                *later.document));
                        acquired.set_value();
                        releaseSignal.wait();
                    });
                    ready.wait();
                });
        closed = application.closeAllDocuments();
    }
    release.set_value();
    if (owner.joinable()) {
        owner.join();
    }
    EXPECT_TRUE(callbackCalled);
    EXPECT_FALSE(closed);
    EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_TRUE(application.closeAllDocuments());
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllGuiAdmissionRefusesOtherThreadAccessAndRollsBack)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    ASSERT_LT(firstName, later.name);
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    auto gate = App::propertyLinkLifetimeGate(later.document->collaborationService()).lock();
    ASSERT_TRUE(gate);

    {
        std::promise<bool> acquired;
        std::promise<void> release;
        auto releaseSignal = release.get_future();
        std::thread owner([&] {
            auto pin = App::propertyLinkPinLifetimeGate(gate);
            acquired.set_value(static_cast<bool>(pin));
            releaseSignal.wait();
        });
        const auto joinOwner = qScopeGuard([&] {
            release.set_value();
            owner.join();
        });
        ASSERT_TRUE(acquired.get_future().get());
        {
            tests::ScopedMainThreadHooks hooks(
                [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
            EXPECT_FALSE(application.closeAllDocuments());
        }
        ASSERT_EQ(application.getDocument(firstName.c_str()), document());
        ASSERT_EQ(application.getDocument(later.name.c_str()), later.document);
        EXPECT_EQ(application.collaborationRegistry().identity(*document()), firstIdentity);
        EXPECT_EQ(application.collaborationRegistry().identity(*later.document), laterIdentity);
        for (auto* doc : {document(), later.document}) {
            auto* lane = doc->executionLane();
            ASSERT_NE(lane, nullptr);
            auto future = lane->postToOwner([] { return 42; });
            ASSERT_EQ(future.wait_for(tests::scaledTimeout(std::chrono::seconds(5))), std::future_status::ready);
            EXPECT_EQ(future.get(), 42);
        }
    }
    EXPECT_TRUE(application.closeAllDocuments());
    EXPECT_EQ(application.getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllExcludedDocumentLeavesBatchReusable)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    ASSERT_EQ(application.getDocuments().size(), 2u);

    {
        App::Document::CloseExclusionScope exclusion(*later.document);
        EXPECT_THROW(App::Application::closeDocumentsForShutdown(), Base::RuntimeError);
        EXPECT_EQ(application.getDocument(firstName.c_str()), document());
        EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
        EXPECT_EQ(application.collaborationRegistry().identity(*document()), firstIdentity);
        EXPECT_EQ(application.collaborationRegistry().identity(*later.document), laterIdentity);
    }

    // A refused batch must release the batch flag as well as leave both
    // documents live, so an ordinary individual close remains available.
    EXPECT_TRUE(application.closeDocument(later.name.c_str()));
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);
    EXPECT_TRUE(application.closeAllDocuments());
    EXPECT_EQ(application.getDocument(firstName.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRefusesChangedDocumentDuringAdmission)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    const auto originalTokens = later.document->getPersistentFileChangeTokens();
    bool changed = false;
    {
        // Model the GUI admission callback without running a nested event loop.
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document& observed) {
                    if (&observed == later.document && !changed) {
                        changed = true;
                        observed.Label.setValue("Changed during close admission");
                    }
                });
        EXPECT_FALSE(application.closeAllDocuments());
    }
    EXPECT_TRUE(changed);
    EXPECT_NE(later.document->getPersistentFileChangeTokens(), originalTokens);
    EXPECT_EQ(application.getDocument(firstName.c_str()), document());
    EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_EQ(application.collaborationRegistry().identity(*document()), firstIdentity);
    EXPECT_EQ(application.collaborationRegistry().identity(*later.document), laterIdentity);
    EXPECT_TRUE(application.closeAllDocuments());
    EXPECT_EQ(application.getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRechecksEpochAfterRecoveryAdmission)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    auto& application = App::GetApplication();
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    const auto firstIdentity = document()->collaborationIdentity();
    const auto previous = later.document->collaborationIdentity();
    const auto fileTokens = later.document->getPersistentFileChangeTokens();
    ASSERT_EQ(application.getDocuments().size(), 2u);
    std::optional<App::DocumentIdentity> recovered;
    {
        tests::ScopedMainThreadHooks hooks(
            [] { return true; }, [](std::function<void()>&& fn, bool) { fn(); });
        fastsignals::scoped_connection connection =
            application.signalBeforeCloseDocumentLifecycleAdmission.connect(
                [&](App::Document& observed) {
                    if (&observed == later.document) {
                        recovered = application.advanceDocumentCollaborationEpoch(
                            observed, App::RecoverySnapshotSaveOptions {}, "Recover before close");
                    }
                });
        EXPECT_FALSE(application.closeAllDocuments());
    }
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->instanceId, previous.instanceId);
    EXPECT_NE(recovered->lifecycleEpoch, previous.lifecycleEpoch);
    EXPECT_EQ(later.document->getPersistentFileChangeTokens(), fileTokens);
    EXPECT_EQ(application.getDocument(firstName.c_str()), document());
    EXPECT_EQ(application.getDocument(later.name.c_str()), later.document);
    EXPECT_EQ(application.collaborationRegistry().identity(*document()), firstIdentity);
    EXPECT_EQ(application.collaborationRegistry().identity(*later.document), recovered);

    EXPECT_TRUE(application.closeAllDocuments());
    EXPECT_EQ(application.getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(application.getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, closeAllRollsBackWhenSecondTombstoneReservationFails)
{
    if (!isIsolatedCloseAllChild()) {
        expectIsolatedCloseAllTest();
        return;
    }
    ScopedApplicationDocument later("zzCloseAllLater");
    ASSERT_NE(later.document, nullptr);
    const std::string firstName = document()->getName();
    ASSERT_LT(firstName, later.name);
    const auto firstIdentity = document()->collaborationIdentity();
    const auto laterIdentity = later.document->collaborationIdentity();
    ASSERT_EQ(App::GetApplication().getDocuments().size(), 2u);
    TombstonePreparationHookReset hookReset;
    batchTombstoneReservations = 0;
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(
        &failSecondBatchTombstoneReservation);
    EXPECT_THROW(App::GetApplication().closeAllDocuments(), std::bad_alloc);
    batchTombstoneReservations = 0;
    EXPECT_THROW(App::Application::closeDocumentsForShutdown(), Base::RuntimeError);
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(
        &throwNonStandardClosePreparationFailure);
    EXPECT_THROW(App::Application::closeDocumentsForShutdown(), Base::RuntimeError);
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(nullptr);

    ASSERT_EQ(App::GetApplication().getDocument(firstName.c_str()), document());
    ASSERT_EQ(App::GetApplication().getDocument(later.name.c_str()), later.document);
    EXPECT_EQ(App::GetApplication().collaborationRegistry().identity(*document()), firstIdentity);
    EXPECT_EQ(App::GetApplication().collaborationRegistry().identity(*later.document), laterIdentity);
    for (auto* doc : {document(), later.document}) {
        auto* lane = doc->executionLane();
        ASSERT_NE(lane, nullptr);
        auto future = lane->postToOwner([] { return 42; });
        ASSERT_EQ(future.wait_for(tests::scaledTimeout(std::chrono::seconds(5))), std::future_status::ready);
        EXPECT_EQ(future.get(), 42);
    }
    EXPECT_TRUE(App::GetApplication().closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(firstName.c_str()), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(later.name.c_str()), nullptr);
}

TEST_F(DocumentCollaborationBoundaryTest, batchCloseStagesAllBeforePublishing)
{
    ScopedApplicationDocument otherDocument("batchCloseOther");
    ASSERT_NE(otherDocument.document, nullptr);
    auto& other = *otherDocument.document;
    App::CollaborationRegistry registry;
    const auto first = registry.registerDocument(*document());
    const auto second = registry.registerDocument(other);
    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> targets {{{document(), first}, {&other, second}}};
    auto prepared = App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets);
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->size(), 2u);
    EXPECT_EQ(registry.identity(*document())->state, App::DocumentLifecycleState::Closing);
    EXPECT_EQ(registry.identity(other)->state, App::DocumentLifecycleState::Closing);
    const auto closedSecond = App::Internal::CollaborationRegistryTestAccess::completeClose(registry, other, (*prepared)[1]);
    const auto closedFirst = App::Internal::CollaborationRegistryTestAccess::completeClose(registry, *document(), (*prepared)[0]);
    ASSERT_TRUE(closedFirst);
    ASSERT_TRUE(closedSecond);
    EXPECT_EQ(closedFirst->instanceId, first.instanceId);
    EXPECT_EQ(closedSecond->instanceId, second.instanceId);
    EXPECT_EQ(closedFirst->state, App::DocumentLifecycleState::Closed);
    EXPECT_EQ(closedSecond->state, App::DocumentLifecycleState::Closed);
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);
}

TEST_F(DocumentCollaborationBoundaryTest, batchCloseRejectsDuplicatesAndStaleTargets)
{
    ScopedApplicationDocument otherDocument("batchCloseOther");
    ASSERT_NE(otherDocument.document, nullptr);
    auto& other = *otherDocument.document;
    App::CollaborationRegistry registry;
    const auto first = registry.registerDocument(*document());
    const auto second = registry.registerDocument(other);
    EXPECT_EQ(second.state, App::DocumentLifecycleState::Live);
    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> duplicate {{{document(), first}, {document(), first}}};
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, duplicate));
    EXPECT_EQ(registry.identity(*document()), first);
    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> targets {{{document(), first}, {&other, second}}};
    const auto advanced = registry.advanceEpoch(other);
    ASSERT_TRUE(advanced);
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets));
    EXPECT_EQ(registry.identity(*document()), first);
    EXPECT_EQ(registry.identity(other), advanced);
    ASSERT_TRUE(registry.markClosing(other));
    const auto otherClosing = registry.identity(other);
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets));
    EXPECT_EQ(registry.identity(*document()), first);
    EXPECT_EQ(registry.identity(other), otherClosing);
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);
}

TEST_F(DocumentCollaborationBoundaryTest, batchCloseRejectsMissingAndUnregisteredTargets)
{
    ScopedApplicationDocument otherDocument("batchCloseUnregistered");
    ASSERT_NE(otherDocument.document, nullptr);
    auto& other = *otherDocument.document;
    App::CollaborationRegistry registry;

    // Both are real live application documents, but this independent registry
    // initially has neither. A failed single close must not register one.
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareOne(registry, other));
    EXPECT_FALSE(registry.identity(other));
    const auto first = registry.registerDocument(*document());

    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> missing {{
        {document(), first}, {nullptr, {}}}};
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, missing));
    EXPECT_EQ(registry.identity(*document()), first);
    EXPECT_FALSE(registry.identity(other));
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);

    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> unregistered {{
        {document(), first}, {&other, {}}}};
    EXPECT_FALSE(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, unregistered));
    EXPECT_EQ(registry.identity(*document()), first);
    EXPECT_FALSE(registry.identity(other));
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);
}

TEST_F(DocumentCollaborationBoundaryTest, batchCloseWithZeroTombstoneCapacity)
{
    ScopedApplicationDocument otherDocument("batchCloseZeroCapacity");
    ASSERT_NE(otherDocument.document, nullptr);
    auto& other = *otherDocument.document;
    App::CollaborationRegistry registry(0);
    const auto first = registry.registerDocument(*document());
    const auto second = registry.registerDocument(other);
    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> targets {{
        {document(), first}, {&other, second}}};

    auto prepared = App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets);
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->size(), 2u);
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);
    EXPECT_EQ(registry.identity(*document())->state, App::DocumentLifecycleState::Closing);
    EXPECT_EQ(registry.identity(other)->state, App::DocumentLifecycleState::Closing);

    const auto closedFirst =
        App::Internal::CollaborationRegistryTestAccess::completeClose(registry, *document(), (*prepared)[0]);
    const auto closedSecond =
        App::Internal::CollaborationRegistryTestAccess::completeClose(registry, other, (*prepared)[1]);
    ASSERT_TRUE(closedFirst);
    ASSERT_TRUE(closedSecond);
    EXPECT_EQ(closedFirst->state, App::DocumentLifecycleState::Closed);
    EXPECT_EQ(closedSecond->state, App::DocumentLifecycleState::Closed);
    EXPECT_FALSE(registry.identity(first.instanceId));
    EXPECT_FALSE(registry.identity(second.instanceId));
}

TEST_F(DocumentCollaborationBoundaryTest, batchCloseRollsBackEarlierTombstoneOnFailure)
{
    ScopedApplicationDocument otherDocument("batchCloseOther");
    ASSERT_NE(otherDocument.document, nullptr);
    auto& other = *otherDocument.document;
    App::CollaborationRegistry registry;
    const auto first = registry.registerDocument(*document());
    const auto second = registry.registerDocument(other);
    const std::array<App::Internal::CollaborationRegistryTestAccess::CloseTarget, 2> targets {{{document(), first}, {&other, second}}};
    TombstonePreparationHookReset hookReset;
    batchTombstoneReservations = 0;
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(&failSecondBatchTombstoneReservation);
    EXPECT_THROW(App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets), std::bad_alloc);
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(nullptr);
    EXPECT_EQ(registry.identity(*document()), first);
    EXPECT_EQ(registry.identity(other), second);
    EXPECT_EQ(App::Internal::CollaborationRegistryTestAccess::reservedSlots(registry), 0u);
    auto prepared = App::Internal::CollaborationRegistryTestAccess::prepareCloses(registry, targets);
    ASSERT_TRUE(prepared);
    EXPECT_TRUE(App::Internal::CollaborationRegistryTestAccess::completeClose(registry, *document(), (*prepared)[0]));
    EXPECT_TRUE(App::Internal::CollaborationRegistryTestAccess::completeClose(registry, other, (*prepared)[1]));
}

TEST_F(DocumentCollaborationBoundaryTest,
       tombstoneReservationFailurePrecedesIrrevocableClosingBoundary)
{
    App::DocumentInitFlags flags;
    flags.createView = false;
    const std::string name =
        App::GetApplication().getUniqueDocumentName("tombstoneReservationFailure");
    auto* closing = App::GetApplication().newDocument(
        name.c_str(), "tombstoneReservationFailure", flags);
    ASSERT_NE(closing, nullptr);
    const auto liveIdentity = closing->collaborationIdentity();
    ASSERT_EQ(liveIdentity.state, App::DocumentLifecycleState::Live);
    ASSERT_FALSE(closing->collaborationRevisionPublicationSuppressed());

    TombstonePreparationHookReset hookReset;
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(
        &throwTombstonePreparationAllocationFailure);
    EXPECT_THROW(App::GetApplication().closeDocument(name.c_str()), std::bad_alloc);
    App::Internal::CollaborationRegistryTestAccess::setTombstonePreparationHook(nullptr);

    ASSERT_EQ(App::GetApplication().getDocument(name.c_str()), closing);
    EXPECT_EQ(closing->collaborationIdentity(), liveIdentity);
    EXPECT_FALSE(closing->collaborationRevisionPublicationSuppressed());
    EXPECT_EQ(
        App::GetApplication().collaborationRegistry().validate(
            liveIdentity.instanceId, liveIdentity.lifecycleEpoch),
        App::DocumentIdentityValidation::Valid);

    ASSERT_TRUE(App::GetApplication().closeDocument(name.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(name.c_str()), nullptr);
    const auto tombstone =
        App::GetApplication().collaborationRegistry().identity(liveIdentity.instanceId);
    ASSERT_TRUE(tombstone.has_value());
    EXPECT_EQ(tombstone->state, App::DocumentLifecycleState::Closed);
    EXPECT_NE(tombstone->lifecycleEpoch, liveIdentity.lifecycleEpoch);
}
#endif

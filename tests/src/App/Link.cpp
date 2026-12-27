// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

#include <QTemporaryDir>
#include <QScopeGuard>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/DocumentCollaborationService.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Interpreter.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectGroup.h>
#include <App/Link.h>
#include <App/Origin.h>
#include <App/Part.h>
#include <Base/Placement.h>
#include <Base/Vector3D.h>

namespace App {
// Available only in developer-test builds; keep the production API unchanged.
AppExport std::recursive_mutex& xlinkRegistryMutexForTesting();
}

using namespace App;

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

class LinkTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("test");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
    std::string _docName;
    App::Document* _doc {};
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

TEST_F(LinkTest, getArrayIndexSimpleInteger)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("42"), 42);
}

TEST_F(LinkTest, getArrayIndexZero)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("0"), 0);
}

TEST_F(LinkTest, getArrayIndexWithDotSuffix)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("7.Face1"), 7);
}

TEST_F(LinkTest, getArrayIndexMultiDigitWithDot)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("123.Edge2"), 123);
}

TEST_F(LinkTest, getArrayIndexTrailingDotOnly)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("99."), 99);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForNull)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(nullptr), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForEmptyString)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(""), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForLeadingDot)
{
    // A dot at position 0 means the segment before the dot is empty
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(".Something"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForAlpha)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("abc"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForMixedAlphaDigit)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("12abc"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForAlphaThenDigit)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("abc12"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForMappedElement)
{
    // Mapped element names start with ";" (ELEMENT_MAP_PREFIX)
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(";Edge1"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForMappedElementWithDigits)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(";42"), -1);
}

TEST_F(LinkTest, getArrayIndexPsubnamePointsPastDot)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex("42.Face1", &rest);
    EXPECT_EQ(idx, 42);
    ASSERT_NE(rest, nullptr);
    EXPECT_STREQ(rest, "Face1");
}

TEST_F(LinkTest, getArrayIndexPsubnameAtEndWhenNoDot)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex("7", &rest);
    EXPECT_EQ(idx, 7);
    ASSERT_NE(rest, nullptr);
    EXPECT_STREQ(rest, "");
}

TEST_F(LinkTest, getArrayIndexPsubnameEmptyAfterTrailingDot)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex("55.", &rest);
    EXPECT_EQ(idx, 55);
    ASSERT_NE(rest, nullptr);
    EXPECT_STREQ(rest, "");
}

TEST_F(LinkTest, getArrayIndexPsubnameWithNestedDots)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex("3.Sub.Face1", &rest);
    EXPECT_EQ(idx, 3);
    ASSERT_NE(rest, nullptr);
    EXPECT_STREQ(rest, "Sub.Face1");
}

TEST_F(LinkTest, getArrayIndexPsubnameUntouchedOnFailure)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex("abc.xyz", &rest);
    EXPECT_EQ(idx, -1);
    // psubname should not have been written to on failure
    EXPECT_EQ(rest, nullptr);
}

TEST_F(LinkTest, getArrayIndexPsubnameUntouchedOnNull)
{
    const char* rest = nullptr;
    int idx = LinkBaseExtension::getArrayIndex(nullptr, &rest);
    EXPECT_EQ(idx, -1);
    EXPECT_EQ(rest, nullptr);
}

TEST_F(LinkTest, getArrayIndexLargeNumber)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("99999"), 99999);
}

TEST_F(LinkTest, getArrayIndexLargestInt)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("2147483647"), 2147483647);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneWhenTooLargeForInt)
{
    const char* rest = nullptr;
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("2147483648"), -1);
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("9999999999.Face1", &rest), -1);
    EXPECT_EQ(rest, nullptr);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForNegative)
{
    // Negative sign is not a digit
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("-1"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForSpace)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex(" 5"), -1);
}

TEST_F(LinkTest, getArrayIndexReturnsMinusOneForDigitWithSpace)
{
    EXPECT_EQ(LinkBaseExtension::getArrayIndex("5 "), -1);
}

// Helper function for the getScaleVector methods, which require a "real" link to work with.
static App::Link* addLink(App::Document* doc)
{
    auto* obj = doc->addObject("App::Link");
    EXPECT_NE(obj, nullptr);
    auto* link = dynamic_cast<App::Link*>(obj);
    EXPECT_NE(link, nullptr);
    return link;
}

namespace
{
bool hasLinkSearchAdmission(const App::DocumentObject& object)
{
    auto* document = object.getDocument();
    const auto attachment = App::Internal::recomputeObjectAttachment(&object);
    if (!document || !attachment || !document->collaborationService().closeAdmissionActive()) {
        return false;
    }
    std::lock_guard lock(App::Internal::recomputeBacklinkMutex());
    const auto token = attachment->target.lock();
    return token && token->xlinkReaders != 0;
}

class LinkSearchScanProbe: public App::DocumentObject
{
public:
    App::DocumentObject* getLinkedObject(bool, Base::Matrix4D*, bool, int) const override
    {
        ++scans;
        sawAdmission = hasLinkSearchAdmission(*this);
        return const_cast<LinkSearchScanProbe*>(this);
    }

    mutable unsigned int scans {0};
    mutable bool sawAdmission {false};
};

class LinkSearchResultProbe final : public App::Link
{
public:
    PyObject* getPyObject() override
    {
        sawAdmission = hasLinkSearchAdmission(*this);
        return App::Link::getPyObject();
    }

    bool sawAdmission {false};
};
}  // namespace

TEST_F(LinkTest, getLinksToVisitsEachBacklinkDocumentInFirstSeenOrder)
{
    auto& application = App::GetApplication();
    struct ScopedDocument
    {
        App::Application& application;
        std::string name;
        App::Document* document;

        ~ScopedDocument()
        {
            if (application.getDocument(name.c_str())) {
                application.closeDocument(name.c_str());
            }
        }
    };

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto firstName = application.getUniqueDocumentName("linkSearchFirst");
    ScopedDocument first {application, firstName, application.newDocument(firstName.c_str())};
    ASSERT_NE(first.document, nullptr);
    const auto secondName = application.getUniqueDocumentName("linkSearchSecond");
    ScopedDocument second {application, secondName, application.newDocument(secondName.c_str())};
    ASSERT_NE(second.document, nullptr);
    _doc->FileName.setValue(directory.filePath(QStringLiteral("target.FCStd")).toStdString());
    first.document->FileName.setValue(directory.filePath(QStringLiteral("first.FCStd")).toStdString());
    second.document->FileName.setValue(directory.filePath(QStringLiteral("second.FCStd")).toStdString());

    auto firstProbeOwner = std::make_unique<LinkSearchScanProbe>();
    auto* firstProbe = firstProbeOwner.get();
    ASSERT_TRUE(first.document->addObject(firstProbe, "ScanProbe"));
    firstProbeOwner.release();
    auto secondProbeOwner = std::make_unique<LinkSearchScanProbe>();
    auto* secondProbe = secondProbeOwner.get();
    ASSERT_TRUE(second.document->addObject(secondProbe, "ScanProbe"));
    secondProbeOwner.release();

    auto* target = _doc->addObject<App::DocumentObject>("Target");
    auto* firstCreated = addLink(first.document);
    auto* firstBacklink = addLink(first.document);
    auto resultProbe = std::make_unique<LinkSearchResultProbe>();
    auto* otherDocumentLink = resultProbe.get();
    ASSERT_TRUE(second.document->addObject(otherDocumentLink, "ResultProbe"));
    resultProbe.release();
    auto* otherDocumentFirstBacklink = addLink(second.document);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(firstCreated, nullptr);
    ASSERT_NE(firstBacklink, nullptr);
    ASSERT_NE(otherDocumentLink, nullptr);
    ASSERT_NE(otherDocumentFirstBacklink, nullptr);

    // Visit the later-created document first, and interleave its backlinks
    // with the other document's. Within a document, scanning follows object
    // creation order rather than the order in which backlinks were added.
    otherDocumentFirstBacklink->LinkedObject.setValue(target);
    firstBacklink->LinkedObject.setValue(target);
    otherDocumentLink->LinkedObject.setValue(target);
    firstCreated->LinkedObject.setValue(target);
    firstProbe->scans = 0;
    secondProbe->scans = 0;

    EXPECT_EQ(application.getLinksTo(target, 0, 1),
              (std::set<App::DocumentObject*> {otherDocumentLink}));
    EXPECT_EQ(firstProbe->scans, 0u);
    EXPECT_EQ(secondProbe->scans, 1u);
    EXPECT_EQ(application.getLinksTo(target, 0, 2),
              (std::set<App::DocumentObject*> {otherDocumentLink, otherDocumentFirstBacklink}));
    EXPECT_EQ(firstProbe->scans, 0u);
    EXPECT_EQ(secondProbe->scans, 2u);
    EXPECT_EQ(application.getLinksTo(target, 0, 0),
              (std::set<App::DocumentObject*> {
                  firstCreated, firstBacklink, otherDocumentLink, otherDocumentFirstBacklink}));
    EXPECT_EQ(firstProbe->scans, 1u);
    EXPECT_EQ(secondProbe->scans, 3u);
    EXPECT_TRUE(firstProbe->sawAdmission);
    EXPECT_TRUE(secondProbe->sawAdmission);
    EXPECT_TRUE(application.getLinksTo(nullptr, App::GetLinkedObject).contains(target));
    application.visitLinksTo(target, 0, 1, [&](const auto& links) {
        EXPECT_EQ(links, (std::set<App::DocumentObject*> {otherDocumentLink}));
        EXPECT_TRUE(hasLinkSearchAdmission(*target));
        EXPECT_TRUE(hasLinkSearchAdmission(*otherDocumentLink));
        EXPECT_FALSE(hasLinkSearchAdmission(*secondProbe));
    });


    Base::PyGILStateLocker lock;
    auto* module = PyImport_ImportModule("FreeCAD");
    ASSERT_NE(module, nullptr);
    const Py::Object app(module, true);
    const Py::Object targetWrapper(target->getPyObject(), true);
    auto* result = PyObject_CallMethod(app.ptr(), "getLinksTo", "Oii", targetWrapper.ptr(), 0, 1);
    ASSERT_NE(result, nullptr);
    const Py::Tuple resultWrappers(result, true);
    EXPECT_EQ(resultWrappers.size(), 1);
    EXPECT_TRUE(otherDocumentLink->sawAdmission);
    EXPECT_FALSE(second.document->collaborationService().closeAdmissionActive());
}

TEST_F(LinkTest, documentLinksToRetainsResultsDuringPythonConversion)
{
    auto* target = _doc->addObject<App::DocumentObject>("Target");
    auto probeOwner = std::make_unique<LinkSearchResultProbe>();
    auto* link = probeOwner.get();
    ASSERT_TRUE(_doc->addObject(link, "LinkProbe"));
    probeOwner.release();
    ASSERT_NE(target, nullptr);
    link->LinkedObject.setValue(target);
    auto* second = addLink(_doc);
    ASSERT_NE(second, nullptr);
    second->LinkedObject.setValue(target);

    Base::PyGILStateLocker lock;
    const Py::Object document(_doc->getPyObject(), true);
    const Py::Object targetWrapper(target->getPyObject(), true);
    auto* result = PyObject_CallMethod(document.ptr(), "getLinksTo", "Oii",
                                       targetWrapper.ptr(), 0, 1);
    ASSERT_NE(result, nullptr);
    const Py::Tuple returned(result, true);
    ASSERT_EQ(returned.size(), 1);
    EXPECT_TRUE(link->sawAdmission);
    const Py::Object linkWrapper(link->getPyObject(), true);
    EXPECT_EQ(returned[0].ptr(), linkWrapper.ptr());
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    auto* linkedResult = PyObject_CallMethod(document.ptr(), "getLinksTo", "Oii",
                                             targetWrapper.ptr(), App::GetLinkedObject, 0);
    ASSERT_NE(linkedResult, nullptr);
    const Py::Tuple linked(linkedResult, true);
    ASSERT_EQ(linked.size(), 1);
    EXPECT_EQ(linked[0].ptr(), targetWrapper.ptr());
}

TEST_F(LinkTest, applicationLinkSearchHandlesRecursiveAndExternalOptions)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("LinkOptionsForeign");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] { application.closeDocument(foreignName.c_str()); });
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("foreign.FCStd")).toStdString());
    auto* target = _doc->addObject<App::DocumentObject>("Target");
    auto* local = addLink(_doc);
    auto* outer = addLink(_doc);
    auto* remote = addLink(foreign);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(local, nullptr);
    ASSERT_NE(outer, nullptr);
    ASSERT_NE(remote, nullptr);
    EXPECT_FALSE(application.hasLinksTo(target));
    local->LinkedObject.setValue(target);
    outer->LinkedObject.setValue(local);
    remote->LinkedObject.setValue(target);
    EXPECT_TRUE(application.hasLinksTo(target));
    EXPECT_EQ(application.getLinksTo(target, App::GetLinkRecursive, 1),
              (std::set<App::DocumentObject*> {local}));
    EXPECT_EQ(application.getLinksTo(target, App::GetLinkRecursive, 0),
              (std::set<App::DocumentObject*> {local, outer, remote}));
    EXPECT_EQ(application.getLinksTo(target, App::GetLinkExternal, 0),
              (std::set<App::DocumentObject*> {remote}));
    EXPECT_EQ(application.getLinksTo(target, App::GetLinkArrayElement, 0),
              (std::set<App::DocumentObject*> {local, remote}));
}

TEST_F(LinkTest, documentLinkSearchWithoutTargetFindsAllLinks)
{
    auto* first = _doc->addObject<App::DocumentObject>("FirstTarget");
    auto* second = _doc->addObject<App::DocumentObject>("SecondTarget");
    auto* firstLink = addLink(_doc);
    auto* secondLink = addLink(_doc);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(firstLink, nullptr);
    ASSERT_NE(secondLink, nullptr);
    firstLink->LinkedObject.setValue(first);
    secondLink->LinkedObject.setValue(second);

    std::set<App::DocumentObject*> nativeResults;
    _doc->getLinksTo(nativeResults, nullptr, 0);
    EXPECT_EQ(nativeResults, (std::set<App::DocumentObject*> {firstLink, secondLink}));
    nativeResults.clear();
    _doc->getLinksTo(nativeResults, nullptr, 0, 1, {secondLink});
    EXPECT_EQ(nativeResults, (std::set<App::DocumentObject*> {secondLink}));

    Base::PyGILStateLocker lock;
    const Py::Object document(_doc->getPyObject(), true);
    const Py::Object firstWrapper(firstLink->getPyObject(), true);
    const Py::Object secondWrapper(secondLink->getPyObject(), true);
    const Py::Object all(PyObject_CallMethod(document.ptr(), "getLinksTo", nullptr), true);
    ASSERT_TRUE(PyTuple_Check(all.ptr()));
    ASSERT_EQ(PyTuple_Size(all.ptr()), 2);
    EXPECT_EQ(PySequence_Contains(all.ptr(), firstWrapper.ptr()), 1);
    EXPECT_EQ(PySequence_Contains(all.ptr(), secondWrapper.ptr()), 1);
}

TEST_F(LinkTest, savedDocumentLinkSearchRestoresLocalAndExternalLinks)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    const auto foreignPath = directory.filePath(QStringLiteral("foreign.FCStd")).toStdString();
    auto foreignName = application.getUniqueDocumentName("SavedLinkForeign");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] {
        if (application.getDocument(foreignName.c_str())) {
            application.closeDocument(foreignName.c_str());
        }
    });

    auto* target = _doc->addObject<App::DocumentObject>("Target");
    auto* local = addLink(_doc);
    auto* outer = addLink(_doc);
    ASSERT_TRUE(target && local && outer);
    const std::string localName = local->getNameInDocument();
    const std::string outerName = outer->getNameInDocument();
    local->LinkedObject.setValue(target);
    outer->LinkedObject.setValue(local);
    ASSERT_TRUE(_doc->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    auto* remote = addLink(foreign);
    ASSERT_NE(remote, nullptr);
    const std::string remoteName = remote->getNameInDocument();
    remote->LinkedObject.setValue(target);
    ASSERT_TRUE(foreign->save());

    ASSERT_TRUE(application.closeDocument(foreignName.c_str()));
    ASSERT_TRUE(application.closeDocument(_docName.c_str()));
    _doc = application.openDocument(sourcePath.c_str());
    ASSERT_NE(_doc, nullptr);
    _docName = _doc->getName();
    foreign = application.openDocument(foreignPath.c_str());
    ASSERT_NE(foreign, nullptr);
    foreignName = foreign->getName();
    target = _doc->getObject("Target");
    auto* reopenedLocal = _doc->getObject(localName.c_str());
    auto* reopenedOuter = _doc->getObject(outerName.c_str());
    auto* reopenedRemote = foreign->getObject(remoteName.c_str());
    ASSERT_TRUE(target && reopenedLocal && reopenedOuter && reopenedRemote);

    Base::PyGILStateLocker lock;
    const Py::Object localDocument(_doc->getPyObject(), true);
    const Py::Object foreignDocument(foreign->getPyObject(), true);
    const Py::Object targetWrapper(target->getPyObject(), true);
    const Py::Object localWrapper(reopenedLocal->getPyObject(), true);
    const Py::Object outerWrapper(reopenedOuter->getPyObject(), true);
    const Py::Object remoteWrapper(reopenedRemote->getPyObject(), true);
    const auto search = [](const Py::Object& document, PyObject* object, int options, int maximum) {
        const Py::Object links(PyObject_CallMethod(document.ptr(), "getLinksTo", "Oii",
                                                  object, options, maximum), true);
        std::set<PyObject*> result;
        if (!PyTuple_Check(links.ptr())) {
            ADD_FAILURE() << "getLinksTo did not return a tuple";
            return result;
        }
        for (Py_ssize_t i = 0; i < PyTuple_Size(links.ptr()); ++i) {
            result.insert(PyTuple_GetItem(links.ptr(), i));
        }
        return result;
    };
    EXPECT_EQ(search(localDocument, targetWrapper.ptr(), 0, 0), (std::set<PyObject*> {localWrapper.ptr()}));
    EXPECT_EQ(search(localDocument, targetWrapper.ptr(), App::GetLinkRecursive, 0),
              (std::set<PyObject*> {localWrapper.ptr(), outerWrapper.ptr()}));
    EXPECT_EQ(search(localDocument, targetWrapper.ptr(), App::GetLinkRecursive, 1),
              (std::set<PyObject*> {localWrapper.ptr()}));
    EXPECT_TRUE(search(localDocument, targetWrapper.ptr(), App::GetLinkExternal, 0).empty());
    EXPECT_EQ(search(foreignDocument, targetWrapper.ptr(), App::GetLinkExternal, 0),
              (std::set<PyObject*> {remoteWrapper.ptr()}));
    EXPECT_EQ(search(foreignDocument, targetWrapper.ptr(), App::GetLinkedObject, 0),
              (std::set<PyObject*> {targetWrapper.ptr()}));
    EXPECT_EQ(search(localDocument, Py_None, App::GetLinkArrayElement, 0),
              (std::set<PyObject*> {localWrapper.ptr(), outerWrapper.ptr()}));
}

TEST_F(LinkTest, documentRootWrappersRetainObjectsDuringConversion)
{
    auto probeOwner = std::make_unique<LinkSearchResultProbe>();
    auto* root = probeOwner.get();
    ASSERT_TRUE(_doc->addObject(root, "RootProbe"));
    probeOwner.release();
    Base::PyGILStateLocker lock;
    const Py::Object document(_doc->getPyObject(), true);
    const Py::Object rootWrapper(root->getPyObject(), true);
    root->sawAdmission = false;
    const Py::Object initial(PyObject_GetAttrString(document.ptr(), "RootObjects"), true);
    ASSERT_TRUE(PyList_Check(initial.ptr()));
    ASSERT_EQ(PyList_Size(initial.ptr()), 1);
    EXPECT_EQ(PyList_GetItem(initial.ptr(), 0), rootWrapper.ptr());
    EXPECT_TRUE(root->sawAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());

    auto* link = addLink(_doc);
    ASSERT_NE(link, nullptr);
    link->LinkedObject.setValue(root);
    const Py::Object linkWrapper(link->getPyObject(), true);
    const Py::Object ordinary(PyObject_GetAttrString(document.ptr(), "RootObjects"), true);
    ASSERT_TRUE(PyList_Check(ordinary.ptr()));
    ASSERT_EQ(PyList_Size(ordinary.ptr()), 1);
    EXPECT_EQ(PyList_GetItem(ordinary.ptr(), 0), linkWrapper.ptr());

    root->sawAdmission = false;
    const Py::Object ignoring(PyObject_GetAttrString(document.ptr(), "RootObjectsIgnoreLinks"), true);
    ASSERT_TRUE(PyList_Check(ignoring.ptr()));
    ASSERT_EQ(PyList_Size(ignoring.ptr()), 2);
    EXPECT_EQ(PyList_GetItem(ignoring.ptr(), 0), rootWrapper.ptr());
    EXPECT_EQ(PyList_GetItem(ignoring.ptr(), 1), linkWrapper.ptr());
    EXPECT_TRUE(root->sawAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
}

TEST_F(LinkTest, linkSearchHandlesDetachedTargetsLimitsAndAdmissionRejection)
{
    auto& application = App::GetApplication();
    const int limit = application.checkLinkDepth(0, App::MessageOption::Quiet);
    EXPECT_EQ(application.checkLinkDepth(limit + 1, App::MessageOption::Quiet), 0);
    EXPECT_EQ(application.checkLinkDepth(limit + 1, App::MessageOption::Error), 0);
    EXPECT_THROW(application.checkLinkDepth(limit + 1, App::MessageOption::Throw),
                 Base::RuntimeError);

    App::DocumentObject detached;
    EXPECT_TRUE(application.getLinksTo(&detached, 0, 0).empty());
    {
        Base::PyGILStateLocker lock;
        const Py::Object docWrapper(_doc->getPyObject(), true);
        const Py::Object detachedWrapper(detached.getPyObject(), true);
        auto* raw = PyObject_CallMethod(docWrapper.ptr(), "getLinksTo", "Oii",
                                        detachedWrapper.ptr(), 0, 0);
        ASSERT_NE(raw, nullptr);
        const Py::Tuple links(raw, true);
        EXPECT_EQ(links.size(), 0);
    }

    auto* target = _doc->addObject<App::DocumentObject>("Target");
    auto* group = _doc->addObject<App::DocumentObjectGroup>("Group");
    auto* child = _doc->addObject<App::DocumentObject>("Child");
    auto* link1 = addLink(_doc);
    auto* link2 = addLink(_doc);
    auto* subLink = addLink(_doc);
    ASSERT_TRUE(target && group && child && link1 && link2 && subLink);
    ASSERT_FALSE(group->addObject(child).empty());
    link1->LinkedObject.setValue(target);
    link2->LinkedObject.setValue(link1);
    subLink->LinkedObject.setValue(group, "Child.");

    const auto otherName = application.getUniqueDocumentName("LinkLimitOther");
    auto* other = application.newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const auto closeOther = qScopeGuard([&] { application.closeDocument(otherName.c_str()); });
    auto* otherTarget = other->addObject<App::DocumentObject>("OtherTarget");
    auto* otherLink = addLink(other);
    ASSERT_TRUE(otherTarget && otherLink);
    otherLink->LinkedObject.setValue(otherTarget);

    EXPECT_EQ(application.getLinksTo(nullptr, 0, 1).size(), 1U);
    EXPECT_EQ(application.getLinksTo(target, 0, 100), (std::set<App::DocumentObject*> {link1}));

    struct LinkBaseExtensionAccess : App::LinkBaseExtension
    {
        static App::DocumentObject* call(
            const App::LinkBaseExtension* ext, bool recurse, Base::Matrix4D* mat, int depth,
            bool noElement, const std::function<bool(const App::DocumentObject*)>& admit)
        {
            using Fn = App::DocumentObject* (App::LinkBaseExtension::*)(
                bool, Base::Matrix4D*, int, bool,
                const std::function<bool(const App::DocumentObject*)>&) const;
            constexpr Fn fn = static_cast<Fn>(&LinkBaseExtensionAccess::getTrueLinkedObject);
            return (ext->*fn)(recurse, mat, depth, noElement, admit);
        }
    };

    const int overflowDepth = application.checkLinkDepth(0, App::MessageOption::Quiet) + 1;
    auto* ext1 = link1->getExtensionByType<App::LinkBaseExtension>();
    auto* ext2 = link2->getExtensionByType<App::LinkBaseExtension>();
    auto* subExt = subLink->getExtensionByType<App::LinkBaseExtension>();
    ASSERT_TRUE(ext1 && ext2 && subExt);
    EXPECT_EQ(ext1->getLink(overflowDepth), nullptr);
    EXPECT_EQ(LinkBaseExtensionAccess::call(
                  ext1, false, nullptr, 0, true,
                  [](const App::DocumentObject*) { return false; }),
              nullptr);
    EXPECT_EQ(LinkBaseExtensionAccess::call(
                  subExt, false, nullptr, 0, true,
                  [child](const App::DocumentObject* object) { return object != child; }),
              nullptr);
    EXPECT_EQ(LinkBaseExtensionAccess::call(
                  ext2, true, nullptr, 0, true,
                  [target](const App::DocumentObject* object) { return object != target; }),
              nullptr);
    subLink->LinkedObject.setValue(group, "Missing.");
    EXPECT_EQ(LinkBaseExtensionAccess::call(
                  subExt, false, nullptr, 0, true,
                  [](const App::DocumentObject*) { return true; }),
              nullptr);
}

// -- getScaleVector --

TEST_F(LinkTest, getScaleVectorDefaultIsUnity)
{
    auto* link = addLink(_doc);
    Base::Vector3d sv = link->getScaleVector();
    EXPECT_DOUBLE_EQ(sv.x, 1.0);
    EXPECT_DOUBLE_EQ(sv.y, 1.0);
    EXPECT_DOUBLE_EQ(sv.z, 1.0);
}

TEST_F(LinkTest, getScaleVectorReflectsUniformScale)
{
    auto* link = addLink(_doc);
    link->Scale.setValue(2.5);
    // ScaleVector property exists on Link, so it takes priority. The Scale->ScaleVector sync
    // happens in extensionOnChanged, so set ScaleVector explicitly to test the accessor.
    link->ScaleVector.setValue(2.5, 2.5, 2.5);
    Base::Vector3d sv = link->getScaleVector();
    EXPECT_DOUBLE_EQ(sv.x, 2.5);
    EXPECT_DOUBLE_EQ(sv.y, 2.5);
    EXPECT_DOUBLE_EQ(sv.z, 2.5);
}

TEST_F(LinkTest, getScaleVectorReflectsNonUniformScale)
{
    auto* link = addLink(_doc);
    link->ScaleVector.setValue(1.0, 2.0, 3.0);
    Base::Vector3d sv = link->getScaleVector();
    EXPECT_DOUBLE_EQ(sv.x, 1.0);
    EXPECT_DOUBLE_EQ(sv.y, 2.0);
    EXPECT_DOUBLE_EQ(sv.z, 3.0);
}

TEST_F(LinkTest, getTransformNoTransformDefaultIsIdentity)
{
    auto* link = addLink(_doc);
    Base::Matrix4D mat = link->getTransform(false);
    EXPECT_TRUE(mat.isUnity());
}

TEST_F(LinkTest, getTransformWithTransformDefaultIsIdentity)
{
    auto* link = addLink(_doc);
    Base::Matrix4D mat = link->getTransform(true);
    EXPECT_TRUE(mat.isUnity());
}

TEST_F(LinkTest, getTransformNoTransformAppliesScaleOnly)
{
    auto* link = addLink(_doc);
    link->ScaleVector.setValue(2.0, 3.0, 4.0);

    Base::Matrix4D mat = link->getTransform(false);

    // Diagonal should contain the scale factors
    EXPECT_DOUBLE_EQ(mat[0][0], 2.0);
    EXPECT_DOUBLE_EQ(mat[1][1], 3.0);
    EXPECT_DOUBLE_EQ(mat[2][2], 4.0);
    // Translation should be zero
    EXPECT_DOUBLE_EQ(mat[0][3], 0.0);
    EXPECT_DOUBLE_EQ(mat[1][3], 0.0);
    EXPECT_DOUBLE_EQ(mat[2][3], 0.0);
}

TEST_F(LinkTest, getTransformNoTransformIgnoresPlacement)
{
    auto* link = addLink(_doc);
    Base::Placement pl(Base::Vector3d(10, 20, 30), Base::Rotation());
    link->LinkPlacement.setValue(pl);

    Base::Matrix4D mat = link->getTransform(false);

    // With transform=false, placement is ignored; only scale matters. Default scale is 1, so
    // the matrix should be identity.
    EXPECT_TRUE(mat.isUnity());
}

TEST_F(LinkTest, getTransformWithTransformIncludesLinkPlacement)
{
    auto* link = addLink(_doc);
    Base::Placement pl(Base::Vector3d(10, 20, 30), Base::Rotation());
    link->LinkPlacement.setValue(pl);

    Base::Matrix4D mat = link->getTransform(true);

    // Translation column should reflect the placement
    EXPECT_DOUBLE_EQ(mat[0][3], 10.0);
    EXPECT_DOUBLE_EQ(mat[1][3], 20.0);
    EXPECT_DOUBLE_EQ(mat[2][3], 30.0);
}

TEST_F(LinkTest, getTransformWithTransformAndScale)
{
    auto* link = addLink(_doc);
    Base::Placement pl(Base::Vector3d(5, 0, 0), Base::Rotation());
    link->LinkPlacement.setValue(pl);
    link->ScaleVector.setValue(2.0, 2.0, 2.0);

    Base::Matrix4D mat = link->getTransform(true);

    // The result is placement * scale. With no rotation, the diagonal carries the scale and
    // the last column carries the translation.
    EXPECT_DOUBLE_EQ(mat[0][0], 2.0);
    EXPECT_DOUBLE_EQ(mat[1][1], 2.0);
    EXPECT_DOUBLE_EQ(mat[2][2], 2.0);
    EXPECT_DOUBLE_EQ(mat[0][3], 5.0);
    EXPECT_DOUBLE_EQ(mat[1][3], 0.0);
    EXPECT_DOUBLE_EQ(mat[2][3], 0.0);
}

TEST_F(LinkTest, getTransformUsesLinkPlacementWhenPropertyExists)
{
    // On App::Link, both LinkPlacement and Placement properties exist. getTransform() checks
    // for the *existence* of LinkPlacement first (not its value), so it always reads from
    // LinkPlacement when both properties are defined.
    auto* link = addLink(_doc);
    Base::Placement pl(Base::Vector3d(1, 2, 3), Base::Rotation());
    link->LinkPlacement.setValue(pl);

    Base::Matrix4D mat = link->getTransform(true);

    EXPECT_DOUBLE_EQ(mat[0][3], 1.0);
    EXPECT_DOUBLE_EQ(mat[1][3], 2.0);
    EXPECT_DOUBLE_EQ(mat[2][3], 3.0);
}

TEST_F(LinkTest, linkPlacementAndPlacementStayInSync)
{
    // LinkPlacement and Placement are aliased: changing one updates the other.
    auto* link = addLink(_doc);
    Base::Placement pl(Base::Vector3d(10, 20, 30), Base::Rotation());
    link->LinkPlacement.setValue(pl);

    // Placement should have been synced to the same value
    auto synced = link->Placement.getValue();
    EXPECT_DOUBLE_EQ(synced.getPosition().x, 10.0);
    EXPECT_DOUBLE_EQ(synced.getPosition().y, 20.0);
    EXPECT_DOUBLE_EQ(synced.getPosition().z, 30.0);

    // Setting Placement should sync back to LinkPlacement
    Base::Placement pl2(Base::Vector3d(7, 8, 9), Base::Rotation());
    link->Placement.setValue(pl2);

    auto synced2 = link->LinkPlacement.getValue();
    EXPECT_DOUBLE_EQ(synced2.getPosition().x, 7.0);
    EXPECT_DOUBLE_EQ(synced2.getPosition().y, 8.0);
    EXPECT_DOUBLE_EQ(synced2.getPosition().z, 9.0);
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

TEST_F(LinkTest, xlinkRegistryReaderWaitsForWriter)
{
    std::unique_lock<std::recursive_mutex> writer(App::xlinkRegistryMutexForTesting());
    std::promise<void> started;
    auto entered = started.get_future();
    auto reader = std::async(std::launch::async, [&] {
        started.set_value();
        return PropertyXLink::hasXLink(_doc);
    });
    entered.wait();
    EXPECT_EQ(reader.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    writer.unlock();
    EXPECT_EQ(reader.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_FALSE(reader.get());
}

TEST_F(LinkTest, xlinkRegistryReaderDuringDocumentClose)
{
    auto& app = App::GetApplication();
    _doc->FileName.setValue("/tmp/xlink-registry-reader.FCStd");
    auto* anchor = _doc->addObject("App::DocumentObject", "Anchor");
    std::atomic<bool> stop {false};
    std::atomic<unsigned int> reads {0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            PropertyXLink::hasXLink(_doc);
            reads.fetch_add(1, std::memory_order_relaxed);
            // Let the closing thread take the registry lock. Valgrind runs one
            // thread at a time, and a reader that never yields kept 85% of it.
            std::this_thread::yield();
        }
    });
    // Join even if document creation/linking throws.
    const auto finish = [&] {
        stop.store(true, std::memory_order_release);
        reader.join();
    };
    try {
        for (int i = 0; i < 2000; ++i) {
            auto* first = app.newDocument("XLinkRegistryFirst");
            auto* second = app.newDocument("XLinkRegistrySecond");
            first->FileName.setValue("/tmp/xlink-registry-first.FCStd");
            second->FileName.setValue("/tmp/xlink-registry-second.FCStd");
            auto* target = second->addObject("App::DocumentObject", "Target");
            auto* forward = addLink(first);
            forward->LinkedObject.setValue(target);
            auto* back = addLink(second);
            back->LinkedObject.setValue(anchor);
            EXPECT_TRUE(PropertyXLink::hasXLink(first));
            EXPECT_TRUE(PropertyXLink::hasXLink(second));
            EXPECT_FALSE(PropertyXLink::hasXLink(_doc));
            app.closeDocument(i % 2 ? "XLinkRegistryFirst" : "XLinkRegistrySecond");
            app.closeDocument(i % 2 ? "XLinkRegistrySecond" : "XLinkRegistryFirst");
        }
    }
    catch (...) {
        finish();
        throw;
    }
    finish();
    EXPECT_GT(reads.load(), 0u);
}

TEST_F(LinkTest, groupHasObjectFindsLinkElements)
{
    auto* part = _doc->addObject<App::Part>("Part");
    auto* target = _doc->addObject("App::DocumentObject", "Target");
    auto* unrelated = _doc->addObject("App::DocumentObject", "Unrelated");
    auto* link = addLink(_doc);
    link->LinkedObject.setValue(target);
    link->ElementCount.setValue(2);
    link->ShowElement.setValue(true);
    part->addObject(link);

    // Also place a link array inside a nested subgroup to exercise recursive group -> link lookup.
    auto* subGroup = _doc->addObject<App::DocumentObjectGroup>("SubGroup");
    auto* nestedLink = addLink(_doc);
    nestedLink->LinkedObject.setValue(target);
    nestedLink->ElementCount.setValue(2);
    nestedLink->ShowElement.setValue(true);
    subGroup->addObject(nestedLink);
    part->addObject(subGroup);

    _doc->recompute();

    const auto elements = link->ElementList.getValues();
    ASSERT_EQ(elements.size(), 2u);
    ASSERT_NE(elements[0], nullptr);
    ASSERT_NE(elements[1], nullptr);
    EXPECT_TRUE(elements[0]->isDerivedFrom<App::LinkElement>());

    EXPECT_FALSE(part->hasObject(elements[0], false));
    EXPECT_TRUE(part->hasObject(elements[0], true));
    EXPECT_TRUE(part->hasObject(elements[1], true));
    EXPECT_FALSE(part->hasObject(target, true));
    EXPECT_FALSE(part->hasObject(unrelated, true));

    const auto nestedElements = nestedLink->ElementList.getValues();
    ASSERT_EQ(nestedElements.size(), 2u);
    ASSERT_NE(nestedElements[0], nullptr);
    EXPECT_FALSE(part->hasObject(nestedElements[0], false));
    EXPECT_TRUE(part->hasObject(nestedElements[0], true));
}

TEST_F(LinkTest, groupHasObjectFindsLinkGroupMembers)
{
    auto* part = _doc->addObject<App::Part>("Part");
    auto* linkGroup = _doc->addObject<App::LinkGroup>("LinkGroup");
    auto* member = _doc->addObject("App::DocumentObject", "Member");
    auto* nestedLinkGroup = _doc->addObject<App::LinkGroup>("NestedLinkGroup");
    auto* deepMember = _doc->addObject("App::DocumentObject", "DeepMember");
    auto* subPart = _doc->addObject<App::Part>("SubPart");
    auto* subPartMember = _doc->addObject("App::DocumentObject", "SubPartMember");
    auto* unrelated = _doc->addObject("App::DocumentObject", "Unrelated");

    nestedLinkGroup->ElementList.setValues({deepMember});
    subPart->addObject(subPartMember);
    linkGroup->ElementList.setValues({member, nestedLinkGroup, subPart});
    part->addObject(linkGroup);
    _doc->recompute();

    EXPECT_FALSE(part->hasObject(member, false));
    EXPECT_TRUE(part->hasObject(member, true));
    EXPECT_TRUE(part->hasObject(deepMember, true));
    EXPECT_TRUE(part->hasObject(subPartMember, true));
    ASSERT_NE(subPart->Origin.getValue(), nullptr);
    EXPECT_TRUE(part->hasObject(subPart->getOrigin(), true));
    EXPECT_FALSE(part->hasObject(unrelated, true));
    EXPECT_FALSE(part->hasObject(nullptr, true));
}

TEST_F(LinkTest, groupHasObjectFindsLinkedPlainGroupMembers)
{
    auto* part = _doc->addObject<App::Part>("Part");
    auto* plainGroup = _doc->addObject<App::DocumentObjectGroup>("PlainGroup");
    auto* plainMember = _doc->addObject("App::DocumentObject", "PlainMember");
    auto* nestedPart = _doc->addObject<App::Part>("NestedPart");
    auto* nestedPartMember = _doc->addObject("App::DocumentObject", "NestedPartMember");
    auto* externalPart = _doc->addObject<App::Part>("ExternalPart");
    auto* externalPartChild = _doc->addObject("App::DocumentObject", "ExternalPartChild");
    auto* afterLinks = _doc->addObject("App::DocumentObject", "AfterLinks");
    auto* unrelated = _doc->addObject("App::DocumentObject", "Unrelated");

    nestedPart->addObject(nestedPartMember);
    plainGroup->addObject(plainMember);
    plainGroup->addObject(nestedPart);
    externalPart->addObject(externalPartChild);

    auto* link1 = addLink(_doc);
    link1->LinkedObject.setValue(plainGroup);
    auto* link2 = addLink(_doc);
    link2->LinkedObject.setValue(plainGroup);
    auto* linkToPart = addLink(_doc);
    linkToPart->LinkedObject.setValue(externalPart);

    // Two links referencing the same plain group form a diamond DAG, not a cycle.
    part->addObject(link1);
    part->addObject(link2);
    part->addObject(linkToPart);
    part->addObject(afterLinks);
    _doc->recompute();

    EXPECT_FALSE(part->hasObject(plainMember, false));
    EXPECT_TRUE(part->hasObject(plainMember, true));
    EXPECT_TRUE(part->hasObject(nestedPartMember, true));
    ASSERT_NE(nestedPart->Origin.getValue(), nullptr);
    EXPECT_TRUE(part->hasObject(nestedPart->getOrigin(), true));
    EXPECT_TRUE(part->hasObject(afterLinks, true));
    EXPECT_FALSE(part->hasObject(plainGroup, true));
    EXPECT_FALSE(part->hasObject(externalPartChild, true));
    EXPECT_FALSE(part->hasObject(unrelated, true));
}

TEST_F(LinkTest, groupHasObjectDetectsCyclesAcrossLinksAndGroups)
{
    auto* part = _doc->addObject<App::Part>("Part");
    auto* lg1 = _doc->addObject<App::LinkGroup>("CycleLinkGroup1");
    auto* lg2 = _doc->addObject<App::LinkGroup>("CycleLinkGroup2");
    auto* member = _doc->addObject("App::DocumentObject", "CycleMember");
    auto* unrelated = _doc->addObject("App::DocumentObject", "CycleUnrelated");

    lg2->ElementList.setValues({member});
    lg1->ElementList.setValues({lg2});
    part->addObject(lg1);
    EXPECT_TRUE(part->hasObject(member, true));

    // Close the LinkGroup cycle: part -> lg1 -> lg2 -> lg1
    lg2->ElementList.setValues({member, lg1});
    EXPECT_TRUE(part->hasObject(member, true));
    EXPECT_FALSE(part->hasObject(unrelated, true));

    // Mixed plain group <-> Link cycle: plainGroup -> selfLink -> plainGroup
    auto* plainGroup = _doc->addObject<App::DocumentObjectGroup>("CyclePlainGroup");
    auto* selfLink = addLink(_doc);
    plainGroup->addObject(selfLink);
    selfLink->LinkedObject.setValue(plainGroup);
    EXPECT_FALSE(plainGroup->hasObject(unrelated, true));

    // Part -> LinkGroup -> Part cycle
    auto* part2 = _doc->addObject<App::Part>("CyclePart2");
    auto* lgBack = _doc->addObject<App::LinkGroup>("CycleLinkGroupBack");
    lgBack->ElementList.setValues({part2});
    part2->addObject(lgBack);
    EXPECT_FALSE(part2->hasObject(unrelated, true));

    // Clear cyclic links before document teardown.
    lg2->ElementList.setValues({});
    lg1->ElementList.setValues({});
    lgBack->ElementList.setValues({});
    selfLink->LinkedObject.setValue(nullptr);
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"
#include <gmock/gmock.h>

#include <algorithm>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectGroup.h>
#include <App/Expression.h>
#include <App/FeatureTest.h>
#include <App/Link.h>
#include <App/ObjectIdentifier.h>
#include <App/Part.h>
#include <App/PropertyLinks.h>
#include <App/GeoFeatureGroupExtension.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Interpreter.h>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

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

}  // namespace App::Internal

using namespace App;

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

class DocumentObjectTest: public ::testing::Test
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
    std::string _docName {};
    App::Document* _doc {};
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)
};

namespace
{
class PartWithObservedSubObject final : public App::Part
{
public:
    App::DocumentObject* getSubObject(const char* subname,
                                     PyObject** pyObj = nullptr,
                                     Base::Matrix4D* mat = nullptr,
                                     bool transform = true,
                                     int depth = 0) const override
    {
        if (observe) {
            ++observations;
            allAdmitted = allAdmitted && getDocument()->collaborationService().closeAdmissionActive();
        }
        return App::Part::getSubObject(subname, pyObj, mat, transform, depth);
    }

    bool observe {false};
    mutable int observations {0};
    mutable bool allAdmitted {true};
};

class GroupWithObservedWrapper final : public DocumentObjectGroup
{
public:
    PyObject* getPyObject() override
    {
        sawDocumentAdmission = getDocument()->collaborationService().closeAdmissionActive();
        const auto attachment = Internal::recomputeObjectAttachment(this);
        if (attachment) {
            std::lock_guard lock(Internal::recomputeBacklinkMutex());
            if (const auto token = attachment->target.lock()) {
                sawObjectAdmission = token->xlinkReaders != 0;
            }
        }
        return DocumentObjectGroup::getPyObject();
    }

    bool sawDocumentAdmission {false};
    bool sawObjectAdmission {false};
};

class PropertyUsesObservedConsumer final : public FeatureTest
{
public:
    Property* getPropertyByName(const char* name) const override
    {
        if (name && std::string_view(name) == "Placement") {
            sawDocumentAdmission = getDocument()->collaborationService().closeAdmissionActive();
            const auto attachment = Internal::recomputeObjectAttachment(this);
            if (attachment) {
                std::lock_guard lock(Internal::recomputeBacklinkMutex());
                if (const auto token = attachment->target.lock()) {
                    sawObjectAdmission = token->xlinkReaders != 0;
                }
            }
        }
        return FeatureTest::getPropertyByName(name);
    }

    mutable bool sawDocumentAdmission {false};
    mutable bool sawObjectAdmission {false};
};
}  // namespace

TEST_F(DocumentObjectTest, documentIdentifierResolvesNamesLabelsAndAmbiguity)
{
    auto& application = App::GetApplication();
    const auto firstName = application.getUniqueDocumentName("DocumentLookupFirst");
    const auto secondName = application.getUniqueDocumentName("DocumentLookupSecond");
    auto* first = application.newDocument(firstName.c_str());
    auto* second = application.newDocument(secondName.c_str());
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const auto closeDocuments = qScopeGuard([&] {
        if (application.getDocument(secondName.c_str())) {
            application.closeDocument(secondName.c_str());
        }
        if (application.getDocument(firstName.c_str())) {
            application.closeDocument(firstName.c_str());
        }
    });

    auto* owner = _doc->addObject<App::FeatureTest>("LookupOwner");
    ASSERT_NE(owner, nullptr);
    const ObjectIdentifier identifier(owner);
    const auto lookup = [&](std::string value, bool quoted, bool forced, bool* ambiguous) {
        ObjectIdentifier::ReadScope scope;
        auto* document = identifier.getDocument(
            ObjectIdentifier::String(std::move(value), quoted, forced), ambiguous);
        if (document) {
            EXPECT_TRUE(document->collaborationService().closeAdmissionActive());
        }
        return document;
    };
    bool ambiguous = false;
    first->Label.setValue("First Lookup Label");
    second->Label.setValue("Second Lookup Label");
    EXPECT_EQ(lookup(firstName, false, false, &ambiguous), first);
    EXPECT_FALSE(ambiguous);
    EXPECT_EQ(lookup("First Lookup Label", true, false, &ambiguous), first);
    EXPECT_FALSE(ambiguous);

    const auto labelOnly = application.getUniqueDocumentName("DocumentLookupLabelOnly");
    first->Label.setValue(labelOnly.c_str());
    EXPECT_EQ(lookup(labelOnly, false, false, &ambiguous), first);
    EXPECT_FALSE(ambiguous);
    EXPECT_EQ(lookup(labelOnly, false, true, &ambiguous), nullptr);
    EXPECT_FALSE(ambiguous);
    EXPECT_EQ(lookup(labelOnly, true, true, &ambiguous), first);
    EXPECT_FALSE(ambiguous);

    first->Label.setValue(firstName.c_str());
    EXPECT_EQ(lookup(firstName, false, false, &ambiguous), first);
    EXPECT_FALSE(ambiguous);

    first->Label.setValue("Relabeled Lookup Document");
    EXPECT_EQ(lookup("First Lookup Label", true, false, &ambiguous), nullptr);
    EXPECT_FALSE(ambiguous);
    EXPECT_EQ(lookup("Relabeled Lookup Document", true, false, &ambiguous), first);
    EXPECT_FALSE(ambiguous);

    second->Label.setValue("Relabeled Lookup Document");
    ASSERT_STREQ(first->Label.getValue(), second->Label.getValue());
    EXPECT_EQ(lookup("Relabeled Lookup Document", true, false, &ambiguous), nullptr);
    EXPECT_TRUE(ambiguous);
    EXPECT_EQ(lookup("Relabeled Lookup Document", true, false, nullptr), nullptr);
    ambiguous = false;
    EXPECT_EQ(lookup(firstName, false, true, &ambiguous), first);
    EXPECT_FALSE(ambiguous);

    second->Label.setValue(firstName.c_str());
    ambiguous = false;
    EXPECT_EQ(lookup(firstName, false, false, &ambiguous), nullptr);
    EXPECT_TRUE(ambiguous);
    EXPECT_EQ(lookup(firstName, false, false, nullptr), nullptr);
    ambiguous = false;
    EXPECT_EQ(lookup(firstName, false, true, &ambiguous), first);
    EXPECT_FALSE(ambiguous);
    EXPECT_EQ(lookup(firstName, true, false, &ambiguous), second);
    EXPECT_FALSE(ambiguous);
}

TEST_F(DocumentObjectTest, unboundIdentifierResolvesOnlyExplicitDocument)
{
    const ObjectIdentifier identifier;
    const ObjectIdentifier::String documentName(_doc->getName(), false, true);
    const auto missingName = App::GetApplication().getUniqueDocumentName("MissingLookupDocument");
    const ObjectIdentifier::String missingDocument(missingName, false, true);

    const auto checkLookup = [&] {
        EXPECT_EQ(identifier.getDocument(), nullptr);
        EXPECT_EQ(identifier.getDocumentObject(), nullptr);
        EXPECT_EQ(identifier.getProperty(), nullptr);
        EXPECT_EQ(identifier.getDocument(documentName), _doc);
        EXPECT_EQ(identifier.getDocument(missingDocument), nullptr);
        EXPECT_EQ(identifier.getDocument(documentName), _doc);
    };
    checkLookup();
    {
        ObjectIdentifier::ReadScope scope;
        checkLookup();
    }
}

TEST_F(DocumentObjectTest, scopedDetachedIdentifierHasNoDocumentOrProperty)
{
    App::FeatureTest detached;
    ObjectIdentifier identifier(&detached, true);
    identifier.addComponent(ObjectIdentifier::SimpleComponent("Distance"));

    ObjectIdentifier::ReadScope scope;
    EXPECT_EQ(identifier.getDocument(), nullptr);
    EXPECT_EQ(identifier.getDocumentObject(), nullptr);
    EXPECT_EQ(identifier.getProperty(), nullptr);
}

TEST_F(DocumentObjectTest, scopedObjectLabelLookupRetainsOnlyAnUnambiguousMatch)
{
    auto preferences = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Document");
    const bool previous = preferences->GetBool("DuplicateLabels");
    preferences->SetBool("DuplicateLabels", true);
    const auto restorePreferences = qScopeGuard([&] { preferences->SetBool("DuplicateLabels", previous); });
    auto* owner = _doc->addObject<App::FeatureTest>("Owner");
    auto* first = _doc->addObject<App::FeatureTest>("First");
    auto* second = _doc->addObject<App::FeatureTest>("Second");
    ASSERT_TRUE(owner && first && second);
    first->Label.setValue("Shared Label");
    second->Label.setValue("Other Label");
    const auto firstAttachment = Internal::recomputeObjectAttachment(first);
    const auto secondAttachment = Internal::recomputeObjectAttachment(second);
    ASSERT_TRUE(firstAttachment && secondAttachment);
    const auto readers = [](const auto& attachment) {
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        const auto token = attachment.target.lock();
        return token ? token->xlinkReaders : 0U;
    };
    const auto firstBaseline = readers(*firstAttachment);
    const auto secondBaseline = readers(*secondAttachment);
    const auto lookup = [&](const char* label) {
        ObjectIdentifier id(owner);
        id.setDocumentObjectName(ObjectIdentifier::String(label, true), true);
        return id;
    };
    const auto shared = lookup("Shared Label");
    const auto missing = lookup("Missing Label");
    EXPECT_EQ(shared.getDocumentObject(), first);
    EXPECT_EQ(missing.getDocumentObject(), nullptr);
    {
        ObjectIdentifier::ReadScope scope;
        EXPECT_EQ(shared.getDocumentObject(), first);
        EXPECT_GT(readers(*firstAttachment), firstBaseline);
        EXPECT_EQ(readers(*secondAttachment), secondBaseline);
    }
    EXPECT_EQ(readers(*firstAttachment), firstBaseline);
    EXPECT_EQ(readers(*secondAttachment), secondBaseline);
    {
        ObjectIdentifier::ReadScope scope;
        EXPECT_EQ(missing.getDocumentObject(), nullptr);
        EXPECT_EQ(readers(*firstAttachment), firstBaseline);
        EXPECT_EQ(readers(*secondAttachment), secondBaseline);
    }
    second->Label.setValue("Shared Label");
    ASSERT_STREQ(first->Label.getValue(), second->Label.getValue());
    EXPECT_EQ(shared.getDocumentObject(), nullptr);
    {
        ObjectIdentifier::ReadScope scope;
        EXPECT_EQ(shared.getDocumentObject(), nullptr);
        EXPECT_EQ(readers(*firstAttachment), firstBaseline);
        EXPECT_EQ(readers(*secondAttachment), secondBaseline);
    }
}

TEST_F(DocumentObjectTest, nestedObjectIdentifierResolvesPropertyWithAndWithoutReadScope)
{
    auto* owner = _doc->addObject<App::FeatureTest>("Owner");
    auto* group = _doc->addObject<App::DocumentObjectGroup>("Group");
    auto* child = _doc->addObject<App::FeatureTest>("Child");
    ASSERT_TRUE(owner && group && child);
    ASSERT_FALSE(group->addObject(child).empty());

    const auto lookup = [&](const char* path) {
        ObjectIdentifier id(owner, std::string("Distance"));
        id.setDocumentObjectName(group, true, ObjectIdentifier::String(path));
        return id;
    };
    const auto nested = lookup("Child.");
    const auto missing = lookup("Missing.");
    EXPECT_EQ(nested.getProperty(), &child->Distance);
    EXPECT_EQ(missing.getProperty(), nullptr);
    {
        ObjectIdentifier::ReadScope scope;
        EXPECT_EQ(nested.getProperty(), &child->Distance);
        EXPECT_EQ(missing.getProperty(), nullptr);
    }
}

TEST_F(DocumentObjectTest, scopedObjectIdentifierResolvesLinkedChildInAnotherDocument)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("IdentifierLinkedChild");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] { application.closeDocument(foreignName.c_str()); });
    _doc->FileName.setValue(directory.filePath(QStringLiteral("local.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("foreign.FCStd")).toStdString());

    auto* owner = _doc->addObject<App::FeatureTest>("Owner");
    auto* link = _doc->addObject<App::Link>("ForeignLink");
    auto ownedGroup = std::make_unique<PartWithObservedSubObject>();
    auto* group = ownedGroup.get();
    ASSERT_TRUE(foreign->addObject(group, "Group"));
    ownedGroup.release();
    auto* child = foreign->addObject<App::FeatureTest>("Child");
    ASSERT_TRUE(owner && link && child);
    ASSERT_FALSE(group->addObject(child).empty());
    link->LinkedObject.setValue(group);

    ObjectIdentifier identifier(owner, std::string("Distance"));
    identifier.setDocumentObjectName(link, true, ObjectIdentifier::String("Child."));
    group->observe = true;
    {
        ObjectIdentifier::ReadScope scope;
        EXPECT_EQ(identifier.getProperty(), &child->Distance);
        EXPECT_GT(group->observations, 0);
        EXPECT_TRUE(group->allAdmitted);
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
        EXPECT_TRUE(foreign->collaborationService().closeAdmissionActive());
    }
    group->observe = false;
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    EXPECT_FALSE(foreign->collaborationService().closeAdmissionActive());
}

TEST_F(DocumentObjectTest, localShorthandAndExplicitLookupAgree)
{
    auto* owner = _doc->addObject<App::FeatureTest>("LookupOwner");
    auto* other = _doc->addObject<App::FeatureTest>("OtherLookup");
    ASSERT_TRUE(owner && other);
    other->Label.setValue("Other Lookup Label");

    ObjectIdentifier shorthand(owner, false);
    for (const auto* component : {"Placement", "Base", "x"}) {
        shorthand.addComponent(ObjectIdentifier::SimpleComponent(component));
    }
    const auto explicitName = ObjectIdentifier::parse(owner, "OtherLookup.Distance");
    const auto explicitLabel = ObjectIdentifier::parse(owner, "<<Other Lookup Label>>.Distance");

    const auto checkLookup = [&] {
        EXPECT_EQ(shorthand.getProperty(), &owner->Placement);
        EXPECT_EQ(explicitName.getProperty(), &other->Distance);
        EXPECT_EQ(explicitLabel.getProperty(), &other->Distance);
        EXPECT_EQ(shorthand.getProperty(), &owner->Placement);
    };
    checkLookup();
    {
        ObjectIdentifier::ReadScope scope;
        checkLookup();
    }
}

TEST_F(DocumentObjectTest, propertyUsesReportsExpressionsWithoutOrdinaryLinks)
{
    auto* source = _doc->addObject<App::FeatureTest>("Source");
    auto* consumer = _doc->addObject<App::FeatureTest>("Consumer");
    ASSERT_TRUE(source && consumer);
    const auto destination = ObjectIdentifier::parse(consumer, "Distance");
    consumer->setExpression(destination,
        std::shared_ptr<Expression>(Expression::parse(consumer, "Source.Distance")));
    const std::set<ObjectIdentifier> expected {destination};
    EXPECT_EQ(DocumentObject::getPropertyUses(&source->Distance), expected);

    // A regular link and an expression may reference the same source object.
    consumer->Link.setValue(source);
    EXPECT_EQ(DocumentObject::getPropertyUses(&source->Distance), expected);
    consumer->clearExpression(destination);
    EXPECT_EQ(consumer->Link.getValue(), source);
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Distance).empty());
}

TEST_F(DocumentObjectTest, propertyUsesReturnsExpressionDestinations)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("PropertyUsesForeign");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] {
        if (application.getDocument(foreignName.c_str())) {
            application.closeDocument(foreignName.c_str());
        }
    });
    _doc->FileName.setValue(directory.filePath(QStringLiteral("local.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("foreign.FCStd")).toStdString());

    auto* source = _doc->addObject<App::FeatureTest>("Source");
    auto* local = _doc->addObject<App::FeatureTest>("LocalConsumer");
    auto* remote = foreign->addObject<App::FeatureTest>("RemoteConsumer");
    auto* unrelated = _doc->addObject<App::FeatureTest>("Unrelated");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(local, nullptr);
    ASSERT_NE(remote, nullptr);
    ASSERT_NE(unrelated, nullptr);
    const auto unrelatedAttachment = Internal::recomputeObjectAttachment(unrelated);
    ASSERT_TRUE(unrelatedAttachment);
    source->Label.setValue("Reference Source Label");
    _doc->Label.setValue("Property Uses Document Label");
    EXPECT_TRUE(DocumentObject::getPropertyUses(nullptr).empty());
    bool invalidOwnerVisited = false;
    const auto invalidOwner = [&](const auto*, const auto&) { invalidOwnerVisited = true; };
    DocumentObject::visitPropertyUses(nullptr, invalidOwner);
    DocumentObject::visitPropertyUses(&_doc->Label, invalidOwner);
    EXPECT_FALSE(invalidOwnerVisited);
    EXPECT_TRUE(DocumentObject::getPropertyUses(&_doc->Label).empty());
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Distance).empty());

    const auto localDistance = ObjectIdentifier::parse(local, "Distance");
    const auto localSubpath = ObjectIdentifier::parse(local, "Placement.Base.x");
    const auto remoteDistance = ObjectIdentifier::parse(remote, "Distance");
    const auto remoteSubpath = ObjectIdentifier::parse(remote, "Placement.Base.x");
    local->setExpression(localDistance,
        std::shared_ptr<Expression>(Expression::parse(local, "Source.Distance")));
    local->setExpression(localSubpath,
        std::shared_ptr<Expression>(Expression::parse(local, "Source.Distance")));
    const auto remoteReference = _docName + "#Source.Distance";
    remote->setExpression(remoteDistance,
        std::shared_ptr<Expression>(Expression::parse(remote, remoteReference.c_str())));
    remote->setExpression(remoteSubpath, std::shared_ptr<Expression>(Expression::parse(
        remote, "<<Property Uses Document Label>>#<<Reference Source Label>>.Distance")));

    const auto uses = DocumentObject::getPropertyUses(&source->Distance);
    const std::set<ObjectIdentifier> expected {
        localDistance, localSubpath, remoteDistance, remoteSubpath};
    EXPECT_EQ(uses, expected);
    ASSERT_EQ(uses.size(), 4U);
    bool visited = false;
    DocumentObject::visitPropertyUses(&source->Distance, [&](const auto* owner, const auto& result) {
        visited = true;
        EXPECT_EQ(owner, source);
        EXPECT_EQ(result, expected);
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
        EXPECT_TRUE(foreign->collaborationService().closeAdmissionActive());
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        const auto token = unrelatedAttachment->target.lock();
        ASSERT_TRUE(token);
        EXPECT_EQ(token->xlinkReaders, 0U);
    });
    EXPECT_TRUE(visited);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    EXPECT_FALSE(foreign->collaborationService().closeAdmissionActive());
    for (const auto& use : uses) {
        if (use == localSubpath) {
            EXPECT_EQ(use.getOwner(), local);
            EXPECT_EQ(use.getProperty(), &local->Placement);
            EXPECT_EQ(use.toString(), localSubpath.toString());
        }
        else if (use == localDistance) {
            EXPECT_EQ(use.getOwner(), local);
            EXPECT_EQ(use.getProperty(), &local->Distance);
        }
        else if (use == remoteDistance) {
            EXPECT_EQ(use.getOwner(), remote);
            EXPECT_EQ(use.getProperty(), &remote->Distance);
        }
        else if (use == remoteSubpath) {
            EXPECT_EQ(use.getOwner(), remote);
            EXPECT_EQ(use.getProperty(), &remote->Placement);
        }
    }
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Placement).empty());
    local->clearExpression(localDistance);
    local->clearExpression(localSubpath);
    remote->clearExpression(remoteDistance);
    remote->clearExpression(remoteSubpath);
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Distance).empty());
}

TEST_F(DocumentObjectTest, savedExpressionUsesResolveAfterReopeningDocuments)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    auto foreignName = application.getUniqueDocumentName("SavedExpressionForeign");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] {
        if (application.getDocument(foreignName.c_str())) {
            application.closeDocument(foreignName.c_str());
        }
    });
    const auto sourcePath = directory.filePath(QStringLiteral("Saved Expression Document.FCStd")).toStdString();
    const auto foreignPath = directory.filePath(QStringLiteral("consumer.FCStd")).toStdString();
    auto* source = _doc->addObject<App::FeatureTest>("Source");
    auto* local = _doc->addObject<App::FeatureTest>("LocalConsumer");
    auto* remote = foreign->addObject<App::FeatureTest>("RemoteConsumer");
    ASSERT_TRUE(source && local && remote);
    ASSERT_TRUE(_doc->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    source->Label.setValue("Saved Expression Source");
    source->Distance.setValue(12.0);
    local->setExpression(ObjectIdentifier::parse(local, "Distance"),
        std::shared_ptr<Expression>(Expression::parse(local, "Source.Distance")));
    remote->setExpression(ObjectIdentifier::parse(remote, "Distance"),
        std::shared_ptr<Expression>(Expression::parse(
            remote, "<<Saved Expression Document>>#<<Saved Expression Source>>.Distance")));
    remote->setExpression(ObjectIdentifier::parse(remote, "Placement.Base.x"),
        std::shared_ptr<Expression>(Expression::parse(
            remote, "<<Saved Expression Document>>#<<Saved Expression Source>>.Distance")));
    _doc->recompute();
    foreign->recompute();
    ASSERT_TRUE(_doc->save());
    ASSERT_TRUE(foreign->save());

    ASSERT_TRUE(application.closeDocument(foreignName.c_str()));
    ASSERT_TRUE(application.closeDocument(_docName.c_str()));
    _doc = application.openDocument(sourcePath.c_str());
    ASSERT_NE(_doc, nullptr);
    _docName = _doc->getName();
    foreign = application.openDocument(foreignPath.c_str());
    ASSERT_NE(foreign, nullptr);
    foreignName = foreign->getName();
    source = dynamic_cast<App::FeatureTest*>(_doc->getObject("Source"));
    local = dynamic_cast<App::FeatureTest*>(_doc->getObject("LocalConsumer"));
    remote = dynamic_cast<App::FeatureTest*>(foreign->getObject("RemoteConsumer"));
    ASSERT_TRUE(source && local && remote);
    EXPECT_STREQ(_doc->Label.getValue(), "Saved Expression Document");
    EXPECT_STREQ(source->Label.getValue(), "Saved Expression Source");
    EXPECT_DOUBLE_EQ(source->Distance.getValue(), 12.0);
    EXPECT_DOUBLE_EQ(local->Distance.getValue(), 12.0);
    EXPECT_DOUBLE_EQ(remote->Distance.getValue(), 12.0);

    const auto localDistance = ObjectIdentifier::parse(local, "Distance");
    const auto remoteDistance = ObjectIdentifier::parse(remote, "Distance");
    const auto remoteSubpath = ObjectIdentifier::parse(remote, "Placement.Base.x");
    const std::set<ObjectIdentifier> expected {localDistance, remoteDistance, remoteSubpath};
    bool visited = false;
    DocumentObject::visitPropertyUses(&source->Distance, [&](const auto* owner, const auto& uses) {
        visited = true;
        EXPECT_EQ(owner, source);
        EXPECT_EQ(uses, expected);
    });
    EXPECT_TRUE(visited);
    EXPECT_EQ(DocumentObject::getPropertyUses(&source->Distance), expected);
}

TEST_F(DocumentObjectTest, pythonBacklinksRetainEachReturnedObject)
{
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto ownedParent = std::make_unique<GroupWithObservedWrapper>();
    auto ownedAncestor = std::make_unique<GroupWithObservedWrapper>();
    auto* parent = ownedParent.get();
    auto* ancestor = ownedAncestor.get();
    ASSERT_NE(child, nullptr);
    ASSERT_TRUE(_doc->addObject(parent, "Parent"));
    ownedParent.release();
    ASSERT_TRUE(_doc->addObject(ancestor, "Ancestor"));
    ownedAncestor.release();
    ASSERT_FALSE(parent->addObject(child).empty());
    ASSERT_FALSE(ancestor->addObject(parent).empty());

    Base::PyGILStateLocker lock;
    const Py::Object wrapper(child->getPyObject(), true);
    const Py::Object result(PyObject_GetAttrString(wrapper.ptr(), "InListRecursive"), true);
    ASSERT_TRUE(PyList_Check(result.ptr()));
    ASSERT_EQ(PyList_Size(result.ptr()), 2);
    EXPECT_TRUE(parent->sawDocumentAdmission);
    EXPECT_TRUE(parent->sawObjectAdmission);
    EXPECT_TRUE(ancestor->sawDocumentAdmission);
    EXPECT_TRUE(ancestor->sawObjectAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    const Py::Object expectedParent(parent->getPyObject(), true);
    const Py::Object expectedAncestor(ancestor->getPyObject(), true);
    EXPECT_EQ(PyList_GetItem(result.ptr(), 0), expectedParent.ptr());
    EXPECT_EQ(PyList_GetItem(result.ptr(), 1), expectedAncestor.ptr());

    auto* reference = dynamic_cast<App::PropertyLink*>(
        parent->addDynamicProperty("App::PropertyLink", "AdditionalReference"));
    ASSERT_NE(reference, nullptr);
    reference->setValue(child);

    const Py::Object direct(PyObject_GetAttrString(wrapper.ptr(), "InList"), true);
    ASSERT_TRUE(PyList_Check(direct.ptr()));
    ASSERT_EQ(PyList_Size(direct.ptr()), 2);
    EXPECT_EQ(PyList_GetItem(direct.ptr(), 0), expectedParent.ptr());
    EXPECT_EQ(PyList_GetItem(direct.ptr(), 1), expectedParent.ptr());
    EXPECT_TRUE(parent->sawDocumentAdmission);
    EXPECT_TRUE(parent->sawObjectAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
}

TEST_F(DocumentObjectTest, firstParentWalksAdmittedBacklinks)
{
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* before = _doc->addObject<App::FeatureTest>("Before");
    auto* group = _doc->addObject<App::DocumentObjectGroup>("Group");
    auto* after = _doc->addObject<App::FeatureTest>("After");
    ASSERT_TRUE(child && before && group && after);
    auto* beforeReference = freecad_cast<App::PropertyLink*>(
        before->addDynamicProperty("App::PropertyLink", "ChildRef"));
    auto* afterReference = freecad_cast<App::PropertyLink*>(
        after->addDynamicProperty("App::PropertyLink", "ChildRef"));
    ASSERT_TRUE(beforeReference && afterReference);
    beforeReference->setValue(child);
    ASSERT_FALSE(group->addObject(child).empty());
    afterReference->setValue(child);

    static std::atomic<int> hookCalls {0};
    hookCalls.store(0);
    const auto previousHook = Internal::inListExAdjacencyTestHook().exchange(
        [](const DocumentObject&) { hookCalls.fetch_add(1); }, std::memory_order_acq_rel);
    const auto restoreHook = qScopeGuard([&] {
        Internal::inListExAdjacencyTestHook().store(previousHook, std::memory_order_release);
    });

    EXPECT_EQ(child->getFirstParent(), group);
    EXPECT_GE(hookCalls.load(), 1);
    EXPECT_EQ(before->getFirstParent(), nullptr);
    EXPECT_EQ(group->getFirstParent(), nullptr);
}

TEST_F(DocumentObjectTest, readFirstParentKeepsParentAdmitted)
{
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* before = _doc->addObject<App::FeatureTest>("Before");
    auto* group = _doc->addObject<App::DocumentObjectGroup>("Group");
    auto* after = _doc->addObject<App::FeatureTest>("After");
    ASSERT_TRUE(child && before && group && after);
    auto* beforeReference = freecad_cast<App::PropertyLink*>(
        before->addDynamicProperty("App::PropertyLink", "ChildRef"));
    auto* afterReference = freecad_cast<App::PropertyLink*>(
        after->addDynamicProperty("App::PropertyLink", "ChildRef"));
    ASSERT_TRUE(beforeReference && afterReference);
    beforeReference->setValue(child);
    ASSERT_FALSE(group->addObject(child).empty());
    afterReference->setValue(child);

    {
        const auto parent = child->readFirstParent();
        ASSERT_TRUE(parent);
        EXPECT_EQ(parent.object, group);
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
    }
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    EXPECT_FALSE(before->readFirstParent());
    EXPECT_FALSE(group->readFirstParent());

    std::promise<void> locked;
    std::promise<void> unlock;
    auto unlockFuture = unlock.get_future().share();
    std::thread holder([&] {
        std::lock_guard lock(Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(*_doc));
        locked.set_value();
        unlockFuture.wait();
    });
    const auto releaseHolder = qScopeGuard([&] {
        unlock.set_value();
        holder.join();
    });
    locked.get_future().wait();
    EXPECT_THROW(static_cast<void>(child->readFirstParent()), Base::RuntimeError);
}

TEST_F(DocumentObjectTest, firstParentWrapperKeepsParentAdmitted)
{
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* before = _doc->addObject<App::FeatureTest>("Before");
    auto ownedGroup = std::make_unique<GroupWithObservedWrapper>();
    auto* group = ownedGroup.get();
    auto* other = _doc->addObject<App::FeatureTest>("Other");
    ASSERT_TRUE(child && before && other);
    ASSERT_TRUE(_doc->addObject(group, "ObservedGroup"));
    ownedGroup.release();
    auto* beforeReference = freecad_cast<App::PropertyLink*>(
        before->addDynamicProperty("App::PropertyLink", "ChildRef"));
    ASSERT_NE(beforeReference, nullptr);
    beforeReference->setValue(child);
    ASSERT_FALSE(group->addObject(child).empty());
    auto* reference = freecad_cast<App::PropertyLink*>(
        other->addDynamicProperty("App::PropertyLink", "ChildRef"));
    ASSERT_NE(reference, nullptr);
    reference->setValue(child);

    Base::PyGILStateLocker lock;
    const Py::Object childWrapper(child->getPyObject(), true);
    auto* result = PyObject_CallMethod(childWrapper.ptr(), "getParent", nullptr);
    ASSERT_NE(result, nullptr);
    const Py::Object parent(result, true);
    EXPECT_NE(parent.ptr(), Py_None);
    EXPECT_TRUE(group->sawDocumentAdmission);
    EXPECT_TRUE(group->sawObjectAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());

    const Py::Object unparented(_doc->addObject<DocumentObject>("Unparented")->getPyObject(), true);
    auto* none = PyObject_CallMethod(unparented.ptr(), "getParent", nullptr);
    ASSERT_NE(none, nullptr);
    EXPECT_EQ(none, Py_None);
    Py_DECREF(none);
}

TEST_F(DocumentObjectTest, propertyUsesWalksAdmittedBacklinks)
{
    auto* source = _doc->addObject<App::FeatureTest>("Source");
    ASSERT_NE(source, nullptr);
    auto ownedConsumer = std::make_unique<PropertyUsesObservedConsumer>();
    auto* consumer = ownedConsumer.get();
    ASSERT_TRUE(_doc->addObject(consumer, "Consumer"));
    ownedConsumer.release();
    consumer->Link.setValue(source);
    const auto destination = ObjectIdentifier::parse(consumer, "Distance");
    consumer->setExpression(
        destination,
        std::shared_ptr<Expression>(Expression::parse(consumer, "Placement.Base.x")));

    consumer->sawDocumentAdmission = false;
    consumer->sawObjectAdmission = false;
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Distance).empty());
    EXPECT_TRUE(consumer->sawDocumentAdmission);
    EXPECT_TRUE(consumer->sawObjectAdmission);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());

    consumer->clearExpression(destination);
    consumer->setExpression(
        destination,
        std::shared_ptr<Expression>(Expression::parse(consumer, "Source.Distance")));
    const std::set<ObjectIdentifier> expected {destination};
    EXPECT_EQ(DocumentObject::getPropertyUses(&source->Distance), expected);

    EXPECT_TRUE(DocumentObject::getPropertyUses(nullptr).empty());
    App::FeatureTest detached;
    EXPECT_TRUE(DocumentObject::getPropertyUses(&detached.Distance).empty());
    EXPECT_TRUE(DocumentObject::getPropertyUses(&source->Placement).empty());
}

TEST_F(DocumentObjectTest, rootClassificationTracksCompoundBacklinks)
{
    auto* target = _doc->addObject<App::FeatureTest>("RootClassificationTarget");
    auto* link = _doc->addObject<App::Link>("RootClassificationLink");
    auto* other = _doc->addObject<App::FeatureTest>("RootClassificationOther");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(link, nullptr);
    ASSERT_NE(other, nullptr);

    const auto containsTarget = [target](const auto& roots) {
        return std::ranges::find(roots, target) != roots.end();
    };
    EXPECT_TRUE(containsTarget(_doc->getRootObjects()));
    EXPECT_TRUE(containsTarget(_doc->getRootObjectsIgnoreLinks()));

    link->setLink(-1, target);
    ASSERT_FALSE(target->getInList().empty());
    EXPECT_FALSE(containsTarget(_doc->getRootObjects()));
    EXPECT_TRUE(containsTarget(_doc->getRootObjectsIgnoreLinks()));
    EXPECT_TRUE(target->hasOnlyLinkInList());

    auto* linkTargets = dynamic_cast<App::PropertyXLinkList*>(
        link->addDynamicProperty("App::PropertyXLinkList", "AdditionalTargets"));
    ASSERT_NE(linkTargets, nullptr);
    linkTargets->append(target);
    EXPECT_TRUE(target->hasOnlyLinkInList());

    auto* otherTargets = dynamic_cast<App::PropertyXLinkList*>(
        other->addDynamicProperty("App::PropertyXLinkList", "AdditionalTargets"));
    ASSERT_NE(otherTargets, nullptr);
    otherTargets->append(target);
    EXPECT_FALSE(target->hasOnlyLinkInList());
    EXPECT_FALSE(containsTarget(_doc->getRootObjectsIgnoreLinks()));

    otherTargets->setValues(std::vector<App::DocumentObject*> {});
    EXPECT_TRUE(containsTarget(_doc->getRootObjectsIgnoreLinks()));
    EXPECT_TRUE(target->hasOnlyLinkInList());
    linkTargets->setValues(std::vector<App::DocumentObject*> {});
    EXPECT_FALSE(containsTarget(_doc->getRootObjects()));
    EXPECT_TRUE(containsTarget(_doc->getRootObjectsIgnoreLinks()));
    EXPECT_TRUE(target->hasOnlyLinkInList());
}

TEST_F(DocumentObjectTest, recursiveParentsIncludeForeignLinksAndOrderedPaths)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& application = App::GetApplication();
    const auto foreignName = application.getUniqueDocumentName("ForeignParents");
    auto* foreign = application.newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    const auto closeForeign = qScopeGuard([&] {
        if (application.getDocument(foreignName.c_str())) {
            application.closeDocument(foreignName.c_str());
        }
    });
    _doc->FileName.setValue(directory.filePath(QStringLiteral("local.FCStd")).toStdString());
    foreign->FileName.setValue(directory.filePath(QStringLiteral("foreign.FCStd")).toStdString());

    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* inner = _doc->addObject<App::Part>("Inner");
    auto* outer = _doc->addObject<App::Part>("Outer");
    ASSERT_NE(child, nullptr);
    ASSERT_NE(inner, nullptr);
    ASSERT_NE(outer, nullptr);
    ASSERT_FALSE(inner->addObject(child).empty());
    ASSERT_FALSE(outer->addObject(inner).empty());
    auto parents = child->getParents();
    ASSERT_EQ(parents.size(), 1);
    EXPECT_EQ(parents[0].first, outer);
    EXPECT_EQ(parents[0].second, "Inner.Child.");

    auto* linked = foreign->addObject<App::Link>("ForeignLink");
    ASSERT_NE(linked, nullptr);
    linked->LinkedObject.setValue(inner);
    parents = child->getParents();
    EXPECT_THAT(parents, testing::UnorderedElementsAre(
        testing::Pair(outer, "Inner.Child."), testing::Pair(linked, "Child.")));

    std::vector<std::string> labels;
    child->visitParents(0, [&](const auto& paths) {
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
        EXPECT_TRUE(foreign->collaborationService().closeAdmissionActive());
        for (const auto& [parent, path] : paths) {
            labels.push_back(parent->Label.getStrValue());
        }
    });
    EXPECT_THAT(labels, testing::UnorderedElementsAre("Outer", "ForeignLink"));
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    EXPECT_FALSE(foreign->collaborationService().closeAdmissionActive());

    Base::PyGILStateLocker lock;
    const Py::Object wrapper(child->getPyObject(), true);
    const Py::Object result(PyObject_GetAttrString(wrapper.ptr(), "Parents"), true);
    ASSERT_TRUE(PyList_Check(result.ptr()));
    ASSERT_EQ(PyList_Size(result.ptr()), static_cast<Py_ssize_t>(parents.size()));
    for (Py_ssize_t i = 0; i < PyList_Size(result.ptr()); ++i) {
        auto* tuple = PyList_GetItem(result.ptr(), i);
        ASSERT_TRUE(PyTuple_Check(tuple));
        ASSERT_EQ(PyTuple_Size(tuple), 2);
        const Py::Object parentWrapper(parents[i].first->getPyObject(), true);
        EXPECT_EQ(PyTuple_GetItem(tuple, 0), parentWrapper.ptr());
        ASSERT_TRUE(PyUnicode_Check(PyTuple_GetItem(tuple, 1)));
        EXPECT_STREQ(PyUnicode_AsUTF8(PyTuple_GetItem(tuple, 1)), parents[i].second.c_str());
    }
}

TEST_F(DocumentObjectTest, moveKeepsSharedInputAndMovesUnsharedInput)
{
    auto& application = App::GetApplication();
    const auto destinationName = application.getUniqueDocumentName("MoveDestination");
    auto* destination = application.newDocument(destinationName.c_str());
    ASSERT_NE(destination, nullptr);
    const auto closeDestination = qScopeGuard([&] {
        application.closeDocument(destinationName.c_str());
    });

    auto* moving = _doc->addObject<DocumentObject>("Moving");
    auto* remaining = _doc->addObject<DocumentObject>("Remaining");
    auto* shared = _doc->addObject<DocumentObject>("SharedInput");
    auto* exclusive = _doc->addObject<DocumentObject>("ExclusiveInput");
    ASSERT_NE(moving, nullptr);
    ASSERT_NE(remaining, nullptr);
    ASSERT_NE(shared, nullptr);
    ASSERT_NE(exclusive, nullptr);
    auto* movingShared = freecad_cast<App::PropertyLink*>(
        moving->addDynamicProperty("App::PropertyLink", "Shared"));
    auto* movingExclusive = freecad_cast<App::PropertyLink*>(
        moving->addDynamicProperty("App::PropertyLink", "Exclusive"));
    auto* remainingShared = freecad_cast<App::PropertyLink*>(
        remaining->addDynamicProperty("App::PropertyLink", "Shared"));
    ASSERT_NE(movingShared, nullptr);
    ASSERT_NE(movingExclusive, nullptr);
    ASSERT_NE(remainingShared, nullptr);
    movingShared->setValue(shared);
    movingExclusive->setValue(exclusive);
    remainingShared->setValue(shared);

    auto* result = destination->moveObject(moving, true);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getDocument(), destination);
    EXPECT_EQ(_doc->getObject("Moving"), nullptr);
    EXPECT_EQ(_doc->getObject("ExclusiveInput"), nullptr);
    EXPECT_EQ(_doc->getObject("SharedInput"), shared);
    EXPECT_EQ(remainingShared->getValue(), shared);
    auto* copiedShared = destination->getObject("SharedInput");
    auto* copiedExclusive = destination->getObject("ExclusiveInput");
    ASSERT_NE(copiedShared, nullptr);
    ASSERT_NE(copiedExclusive, nullptr);
    EXPECT_NE(copiedShared, shared);
    auto* resultShared = freecad_cast<App::PropertyLink*>(result->getPropertyByName("Shared"));
    auto* resultExclusive = freecad_cast<App::PropertyLink*>(result->getPropertyByName("Exclusive"));
    ASSERT_NE(resultShared, nullptr);
    ASSERT_NE(resultExclusive, nullptr);
    EXPECT_EQ(resultShared->getValue(), copiedShared);
    EXPECT_EQ(resultExclusive->getValue(), copiedExclusive);
}

TEST_F(DocumentObjectTest, attachedObjectVisitorKeepsObjectAndDocumentAdmitted)
{
    auto* object = _doc->addObject<DocumentObject>("Selection");
    ASSERT_NE(object, nullptr);
    const auto attachment = Internal::recomputeObjectAttachment(object);
    ASSERT_TRUE(attachment);
    std::string name;
    DocumentObject::visitAttachedObject(object, [&](const DocumentObject& attached) {
        EXPECT_EQ(&attached, object);
        name = attached.getNameInDocument();
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        const auto token = attachment->target.lock();
        ASSERT_TRUE(token);
        EXPECT_GT(token->xlinkReaders, 0);
    });
    EXPECT_EQ(name, "Selection");
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());

    DocumentObject detached;
    DocumentObject::visitAttachedObject(&detached, [&](const DocumentObject&) {
        ADD_FAILURE() << "Detached selection was visited";
    });
    DocumentObject::visitAttachedObject(nullptr, [&](const DocumentObject&) {
        ADD_FAILURE() << "Null selection was visited";
    });
}

TEST_F(DocumentObjectTest, attachedParentVisitorKeepsRootAndParentsAdmitted)
{
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* parent = _doc->addObject<App::Part>("Parent");
    ASSERT_NE(child, nullptr);
    ASSERT_NE(parent, nullptr);
    ASSERT_FALSE(parent->addObject(child).empty());
    const auto childAttachment = Internal::recomputeObjectAttachment(child);
    const auto parentAttachment = Internal::recomputeObjectAttachment(parent);
    ASSERT_TRUE(childAttachment);
    ASSERT_TRUE(parentAttachment);
    int calls = 0;
    DocumentObject::visitAttachedParents(child, 0, [&](const DocumentObject& root, auto&& paths) {
        ++calls;
        EXPECT_EQ(&root, child);
        ASSERT_EQ(paths.size(), 1U);
        EXPECT_EQ(paths.front().first, parent);
        EXPECT_EQ(paths.front().second, "Child.");
        EXPECT_TRUE(_doc->collaborationService().closeAdmissionActive());
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        const auto childToken = childAttachment->target.lock();
        const auto parentToken = parentAttachment->target.lock();
        ASSERT_TRUE(childToken);
        ASSERT_TRUE(parentToken);
        EXPECT_GT(childToken->xlinkReaders, 0);
        EXPECT_GT(parentToken->xlinkReaders, 0);
    });
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());

    DocumentObject detached;
    DocumentObject::visitAttachedParents(&detached, 0,
        [&](const DocumentObject&, auto&&) { ADD_FAILURE() << "Detached root was visited"; });
    DocumentObject::visitAttachedParents(nullptr, 0,
        [&](const DocumentObject&, auto&&) { ADD_FAILURE() << "Null root was visited"; });
    int detachedCalls = 0;
    detached.visitParents(0, [&](auto&& paths) {
        ++detachedCalls;
        EXPECT_TRUE(paths.empty());
    });
    EXPECT_EQ(detachedCalls, 1);
}

TEST_F(DocumentObjectTest, postedAttachedPairRunsOnOwnerWithBothObjectsAdmitted)
{
    auto* owner = _doc->addObject<DocumentObject>("Owner");
    auto* source = _doc->addObject<DocumentObject>("Source");
    auto* lane = _doc->executionLane();
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(lane, nullptr);
    auto completed = std::make_shared<std::promise<void>>();
    auto finished = completed->get_future();
    ASSERT_TRUE(DocumentObject::postAttachedPairToOwner(owner, source,
        [owner, source, lane, document = _doc, completed](DocumentObject& admittedOwner,
                                                          const DocumentObject& admittedSource) {
            EXPECT_TRUE(lane->isOwnerThread());
            EXPECT_EQ(&admittedOwner, owner);
            EXPECT_EQ(&admittedSource, source);
            EXPECT_TRUE(document->collaborationService().closeAdmissionActive());
            const auto first = Internal::recomputeObjectAttachment(&admittedOwner);
            const auto second = Internal::recomputeObjectAttachment(&admittedSource);
            EXPECT_TRUE(first);
            EXPECT_TRUE(second);
            {
                std::lock_guard lock(Internal::recomputeBacklinkMutex());
                if (first && second) {
                    const auto firstToken = first->target.lock();
                    const auto secondToken = second->target.lock();
                    EXPECT_TRUE(firstToken && firstToken->xlinkReaders);
                    EXPECT_TRUE(secondToken && secondToken->xlinkReaders);
                }
            }
            completed->set_value();
        }));
    ASSERT_EQ(finished.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    lane->dispatchToOwner([&] {
        EXPECT_FALSE(DocumentObject::postAttachedPairToOwner(owner, source,
            [](DocumentObject&, const DocumentObject&) { ADD_FAILURE() << "Unexpected post"; }));
    });
}

TEST_F(DocumentObjectTest, postedAttachedPairHandlesDetachedAndCallbackExceptions)
{
    auto* owner = _doc->addObject<DocumentObject>("Owner");
    auto* source = _doc->addObject<DocumentObject>("Source");
    auto* doomed = _doc->addObject<DocumentObject>("Doomed");
    auto* lane = _doc->executionLane();
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(doomed, nullptr);
    ASSERT_NE(lane, nullptr);

    DocumentObject detached;
    EXPECT_FALSE(DocumentObject::postAttachedPairToOwner(&detached, source,
        [](DocumentObject&, const DocumentObject&) { ADD_FAILURE() << "Detached owner posted"; }));
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, &detached,
        [](DocumentObject&, const DocumentObject&) { ADD_FAILURE() << "Detached source ran"; }));

    // Hold the owner lane busy while queuing an idle callback whose second object is removed
    // before the idle queue drains.
    std::promise<void> blockedPromise;
    auto blocked = blockedPromise.get_future();
    std::promise<void> releasePromise;
    auto release = releasePromise.get_future().share();
    auto blocker = lane->postToOwner([&] {
        blockedPromise.set_value();
        release.wait();
        _doc->removeObject("Doomed");
    });
    ASSERT_EQ(blocked.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    std::atomic<bool> skippedRan {false};
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, doomed,
        [&](DocumentObject&, const DocumentObject&) { skippedRan.store(true); }));
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, source,
        [](DocumentObject&, const DocumentObject&) { throw Base::RuntimeError("base error"); }));
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, source,
        [](DocumentObject&, const DocumentObject&) { throw std::runtime_error("std error"); }));
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, source,
        [](DocumentObject&, const DocumentObject&) { throw 42; }));

    auto done = std::make_shared<std::promise<void>>();
    auto finished = done->get_future();
    EXPECT_TRUE(DocumentObject::postAttachedPairToOwner(owner, source,
        [done](DocumentObject&, const DocumentObject&) { done->set_value(); }));

    releasePromise.set_value();
    blocker.get();
    ASSERT_EQ(finished.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_FALSE(skippedRan.load());
}

TEST_F(DocumentObjectTest, visitInListHandlesDiamondAndAdjacencyHook)
{
    auto* leaf = _doc->addObject<DocumentObject>("Leaf");
    auto* left = _doc->addObject<DocumentObject>("Left");
    auto* right = _doc->addObject<DocumentObject>("Right");
    auto* top = _doc->addObject<DocumentObject>("Top");
    ASSERT_TRUE(leaf && left && right && top);
    EXPECT_FALSE(leaf->hasInList());

    auto* leftLink = freecad_cast<App::PropertyLink*>(
        left->addDynamicProperty("App::PropertyLink", "Target"));
    auto* rightLink = freecad_cast<App::PropertyLink*>(
        right->addDynamicProperty("App::PropertyLink", "Target"));
    auto* topLinks = freecad_cast<App::PropertyLinkList*>(
        top->addDynamicProperty("App::PropertyLinkList", "Targets"));
    ASSERT_TRUE(leftLink && rightLink && topLinks);
    leftLink->setValue(leaf);
    rightLink->setValue(leaf);
    topLinks->setValues({left, right});

    static std::atomic<int> hookCalls {0};
    hookCalls.store(0);
    const auto previousHook = Internal::inListExAdjacencyTestHook().exchange(
        [](const DocumentObject&) { hookCalls.fetch_add(1); }, std::memory_order_acq_rel);
    const auto restoreHook = qScopeGuard([&] {
        Internal::inListExAdjacencyTestHook().store(previousHook, std::memory_order_release);
    });

    EXPECT_TRUE(leaf->hasInList());
    std::vector<DocumentObject*> direct;
    leaf->visitInList(false, [&](DocumentObject& object) { direct.push_back(&object); });
    EXPECT_THAT(direct, testing::UnorderedElementsAre(left, right));

    std::vector<DocumentObject*> recursive;
    leaf->visitInList(true, [&](DocumentObject& object) { recursive.push_back(&object); });
    EXPECT_THAT(recursive, testing::UnorderedElementsAre(left, right, top));
    EXPECT_GE(hookCalls.load(), 3);
}

TEST_F(DocumentObjectTest, parentsAndWrappersHandleBusyAndDetachedPaths)
{
    class DetachedSubObjectProvider final : public DocumentObject
    {
    public:
        DocumentObject* getSubObject(const char* subname, PyObject**, Base::Matrix4D*, bool,
                                     int) const override
        {
            if (subname && std::string_view(subname) == "First.") {
                return victim;
            }
            if (subname && std::string_view(subname) == "First.Trigger." && victim) {
                getDocument()->removeObject(victim->getNameInDocument());
                return nullptr;
            }
            return nullptr;
        }

        DocumentObject* victim {nullptr};
    };

    auto* standalone = _doc->addObject<DocumentObject>("Standalone");
    auto* nonGroupRef = _doc->addObject<DocumentObject>("NonGroupRef");
    auto* child = _doc->addObject<DocumentObject>("Child");
    auto* parent = _doc->addObject<App::Part>("Parent");
    auto* unrelatedGroup = _doc->addObject<App::LinkGroup>("UnrelatedGroup");
    ASSERT_TRUE(standalone && nonGroupRef && child && parent && unrelatedGroup);
    ASSERT_FALSE(parent->addObject(child).empty());
    auto* refToStandalone = freecad_cast<App::PropertyLink*>(
        nonGroupRef->addDynamicProperty("App::PropertyLink", "StandaloneRef"));
    auto* refToChild = freecad_cast<App::PropertyLink*>(
        nonGroupRef->addDynamicProperty("App::PropertyLink", "ChildRef"));
    auto* groupRefToChild = freecad_cast<App::PropertyLink*>(
        unrelatedGroup->addDynamicProperty("App::PropertyLink", "ExtraRef"));
    ASSERT_TRUE(refToStandalone && refToChild && groupRefToChild);
    refToStandalone->setValue(standalone);
    refToChild->setValue(child);
    groupRefToChild->setValue(child);
    EXPECT_EQ(standalone->getFirstParent(), nullptr);
    EXPECT_EQ(child->getFirstParent(), parent);
    {
        const auto childParents = child->readParents();
        ASSERT_EQ(childParents.paths.size(), 1U);
        EXPECT_EQ(childParents.paths.front().first, parent);
    }

    auto* victim = _doc->addObject<DocumentObject>("Victim");
    ASSERT_NE(victim, nullptr);
    auto providerOwner = std::make_unique<DetachedSubObjectProvider>();
    auto* provider = providerOwner.get();
    provider->victim = victim;
    ASSERT_TRUE(_doc->addObject(provider, "DetachedProvider"));
    providerOwner.release();

    const int overflowDepth = App::GetApplication().checkLinkDepth(0, MessageOption::Quiet) + 1;
    EXPECT_THROW(static_cast<void>(child->readParents(overflowDepth)), Base::RuntimeError);

    {
        Base::PyGILStateLocker lock;
        const Py::Object parentWrapper(parent->getPyObject(), true);
        auto* validList = PyObject_CallMethod(parentWrapper.ptr(), "getSubObjectList", "s",
                                              "Child.");
        ASSERT_NE(validList, nullptr);
        const Py::List validObjects(validList, true);
        EXPECT_EQ(validObjects.size(), 2U);
    }

    {
        // Keep the removed object alive in the undo stack so its pointer stays valid while
        // getSubObjectList rejects the detached incarnation.
        _doc->openTransaction("DetachVictim");
        Base::PyGILStateLocker lock;
        const Py::Object providerWrapper(provider->getPyObject(), true);
        auto* listResult = PyObject_CallMethod(providerWrapper.ptr(), "getSubObjectList", "s",
                                               "First.Trigger.");
        EXPECT_EQ(listResult, nullptr);
        ASSERT_NE(PyErr_Occurred(), nullptr);
        PyErr_Clear();
        _doc->commitTransaction();
    }

    // Hold the document's commit mutex on a worker thread so ModelReadScope reports busy.
    std::promise<void> lockedPromise;
    auto locked = lockedPromise.get_future();
    std::promise<void> unlockPromise;
    auto unlock = unlockPromise.get_future().share();
    std::thread holder([&] {
        std::lock_guard lock(Internal::DocumentCollaborationConcurrencyTestAccess::commitMutex(*_doc));
        lockedPromise.set_value();
        unlock.wait();
    });
    const auto releaseHolder = qScopeGuard([&] {
        unlockPromise.set_value();
        holder.join();
    });
    ASSERT_EQ(locked.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    EXPECT_THROW(static_cast<void>(DocumentObject::readAttachedObject(child)), Base::RuntimeError);

    {
        Base::PyGILStateLocker lock;
        const Py::Object childWrapper(child->getPyObject(), true);
        EXPECT_EQ(PyObject_GetAttrString(childWrapper.ptr(), "Parents"), nullptr);
        ASSERT_NE(PyErr_Occurred(), nullptr);
        PyErr_Clear();

        const Py::Object docWrapper(_doc->getPyObject(), true);
        EXPECT_EQ(PyObject_GetAttrString(docWrapper.ptr(), "RootObjects"), nullptr);
        ASSERT_NE(PyErr_Occurred(), nullptr);
        PyErr_Clear();

        EXPECT_EQ(PyObject_GetAttrString(docWrapper.ptr(), "RootObjectsIgnoreLinks"), nullptr);
        ASSERT_NE(PyErr_Occurred(), nullptr);
        PyErr_Clear();

        EXPECT_EQ(PyObject_CallMethod(docWrapper.ptr(), "getLinksTo", "Oii",
                                      childWrapper.ptr(), 0, 0),
                  nullptr);
        ASSERT_NE(PyErr_Occurred(), nullptr);
        PyErr_Clear();
    }
}


TEST_F(DocumentObjectTest, getSubObjectList)
{
    // Arrange

    // The name of a Part::Box added to the document
    auto boxName {_doc->addObject("Part::Box")->getNameInDocument()};
    // The name of a Part::Cylinder added to the document
    auto cylName {_doc->addObject("Part::Cylinder")->getNameInDocument()};
    // An App::Part object added to the document
    auto part {_doc->addObject("App::Part")};
    // The name of the App::Part added to the document
    auto partName {part->getNameInDocument()};
    // The name of the object used as argument for the calls of DocumentObject::getSubObjectList()
    auto subName {std::string()};

    // A vector of int used as argument for the call of DocumentObject::getSubObjectList() with
    // argument flatten not set (or set to false)
    auto sizesNoFlatten {std::vector<int>()};
    // A vector of int used as argument for the call of DocumentObject::getSubObjectList() with
    // argument flatten set to true
    auto sizesFlatten {std::vector<int>()};
    // A helper string used to compose the argument of some calls of
    // Base::Interpreter().runString()
    auto cmd {std::string()};

    // Performing a fusion to create an object that will be searched with the calls of
    // DocumentObject::getSubObjectList()
    Base::Interpreter().runString("from BOPTools import BOPFeatures");
    Base::Interpreter().runString("bp = BOPFeatures.BOPFeatures(App.activeDocument())");
    cmd = "bp.make_multi_fuse([\"";
    cmd += boxName;
    cmd += "\", \"";
    cmd += cylName;
    cmd += "\", ])";
    Base::Interpreter().runString(cmd.c_str());
    Base::Interpreter().runString("App.ActiveDocument.recompute()");
    // The name of the fusion object
    auto fuseName {_doc->getObject("Fusion")->getNameInDocument()};

    // Defining the name of the object that will be searched with the calls of
    // DocumentObject::getSubObjectList()
    subName = fuseName;
    subName += ".";
    subName += boxName;
    subName += ".Edge1";

    // Adding the fusion to the App::Part object to test the differences between calling
    // DocumentObject::getSubObjectList() with the flatten argument set to false or set to true
    cmd = "App.ActiveDocument.getObject(\"";
    cmd += partName;
    cmd += "\").addObject(App.ActiveDocument.getObject(\"";
    cmd += fuseName;
    cmd += "\"))";
    Base::Interpreter().runString(cmd.c_str());
    Base::Interpreter().runString("App.ActiveDocument.recompute()");

    // A vector of DocumentObjects used to store the result of the call to
    // DocumentObject::getSubObjectList() without the subname parameter
    auto docSubObjsNoSubName {std::vector<DocumentObject*>()};
    // A vector of DocumentObjects used to store the result of the call to
    // DocumentObject::getSubObjectList() with only the subname parameter
    auto docSubObjsWithSubName {std::vector<DocumentObject*>()};
    // A vector of DocumentObjects used to store the result of the call to
    // DocumentObject::getSubObjectList() with the parameters subname and subsizes
    auto docSubObjsWithSubSizes {std::vector<DocumentObject*>()};
    // A vector of DocumentObjects used to store the result of the call to
    // DocumentObject::getSubObjectList() with the flatten parameter set to true
    auto docSubObjsFlatten {std::vector<DocumentObject*>()};

    // Act
    docSubObjsNoSubName = part->getSubObjectList(nullptr);
    docSubObjsWithSubName = part->getSubObjectList(subName.c_str());
    docSubObjsWithSubSizes = part->getSubObjectList(subName.c_str(), &sizesNoFlatten);
    docSubObjsFlatten = part->getSubObjectList(subName.c_str(), &sizesFlatten, true);

    // Assert

    // If DocumentObject::getSubObjectList() is called without giving the subname argument it
    // returns a vector with only one entry, corresponding to the object that called the method
    EXPECT_EQ(docSubObjsNoSubName.size(), 1);
    EXPECT_EQ(docSubObjsNoSubName[0]->getID(), _doc->getObject(partName)->getID());

    // If DocumentObject::getSubObjectList() is called with the subname argument it returns a vector
    // with one entry for each sub object in the subname plus one entry with the object that called
    // the method
    EXPECT_EQ(docSubObjsWithSubName.size(), 3);
    EXPECT_EQ(docSubObjsWithSubName[0]->getID(), _doc->getObject(partName)->getID());
    EXPECT_EQ(docSubObjsWithSubName[1]->getID(), _doc->getObject(fuseName)->getID());
    EXPECT_EQ(docSubObjsWithSubName[2]->getID(), _doc->getObject(boxName)->getID());

    // If DocumentObject::getSubObjectList() is called with the subsizes argument it returns the
    // same vector of the previous case and the subsizes argument stores the positions in the
    // subname string corresponding to start of the sub objects names.
    // The position takes into account also the '.' in the subname
    EXPECT_EQ(docSubObjsWithSubSizes.size(), 3);
    EXPECT_EQ(docSubObjsWithSubSizes[0]->getID(), _doc->getObject(partName)->getID());
    EXPECT_EQ(docSubObjsWithSubSizes[1]->getID(), _doc->getObject(fuseName)->getID());
    EXPECT_EQ(docSubObjsWithSubSizes[2]->getID(), _doc->getObject(boxName)->getID());
    EXPECT_EQ(sizesNoFlatten.size(), 3);
    EXPECT_EQ(sizesNoFlatten[0], 0);
    EXPECT_EQ(sizesNoFlatten[1], strlen(fuseName) + 1);
    EXPECT_EQ(sizesNoFlatten[2], strlen(fuseName) + strlen(boxName) + 2);

    // If DocumentObject::getSubObjectList() is called with the flattened argument set to true, it
    // returns a vector with all the sub objects in the subname that don't belong to the same
    // App::GeoFeatureGroupExtension object, plus one entry with the object that called the method
    EXPECT_EQ(docSubObjsFlatten.size(), 2);
    EXPECT_EQ(docSubObjsFlatten[0]->getID(), _doc->getObject(partName)->getID());
    EXPECT_EQ(docSubObjsFlatten[1]->getID(), _doc->getObject(boxName)->getID());
    EXPECT_EQ(sizesFlatten.size(), 2);
    EXPECT_EQ(sizesFlatten[0], 0);
    EXPECT_EQ(sizesFlatten[1], strlen(fuseName) + strlen(boxName) + 2);

    // `bp` stays in __main__ and keeps the document's Python wrapper alive
    // after closeDocument(). gtest never calls Application::destruct(), so
    // LSan reports that DocumentPy allocation.
    Base::Interpreter().runString("bp = None");
}

// NOLINTEND(readability-magic-numbers, cppcoreguidelines-avoid-magic-numbers)

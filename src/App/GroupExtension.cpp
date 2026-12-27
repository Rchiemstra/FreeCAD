// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2006 Werner Mayer <wmayer[at]users.sourceforge.net>     *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This library is free software; you can redistribute it and/or         *
 *   modify it under the terms of the GNU Library General Public           *
 *   License as published by the Free Software Foundation; either          *
 *   version 2 of the License, or (at your option) any later version.      *
 *                                                                         *
 *   This library  is distributed in the hope that it will be useful,      *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this library; see the file COPYING.LIB. If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,         *
 *   Suite 330, Boston, MA  02111-1307, USA                                *
 *                                                                         *
 ***************************************************************************/



#include <Base/Tools.h>

#include "Document.h"
#include "GeoFeatureGroupExtension.h"
#include "GroupExtensionPy.h"
#include "Link.h"


using namespace App;
namespace sp = std::placeholders;

EXTENSION_PROPERTY_SOURCE(App::GroupExtension, App::DocumentObjectExtension)

namespace App
{
EXTENSION_PROPERTY_SOURCE_TEMPLATE(App::GroupExtensionPython, App::GroupExtension)

// explicit template instantiation
template class AppExport ExtensionPythonT<GroupExtensionPythonT<GroupExtension>>;
}  // namespace App

GroupExtension::GroupExtension()
{
    initExtensionType(GroupExtension::getExtensionClassTypeId());

    EXTENSION_ADD_PROPERTY_TYPE(Group,
                                (nullptr),
                                "Base",
                                (App::PropertyType)(Prop_None),
                                "List of referenced objects");

    EXTENSION_ADD_PROPERTY_TYPE(_GroupTouched,
                                (false),
                                "Base",
                                PropertyType(Prop_Hidden | Prop_Transient),
                                0);
}

GroupExtension::~GroupExtension() = default;

DocumentObject* GroupExtension::addObject(const char* sType, const char* pObjectName)
{
    DocumentObject* obj = getExtendedObject()->getDocument()->addObject(sType, pObjectName);
    if (!allowObject(obj)) {
        getExtendedObject()->getDocument()->removeObject(obj->getNameInDocument());
        return nullptr;
    }
    addObject(obj);
    return obj;
}

std::vector<DocumentObject*> GroupExtension::addObject(DocumentObject* obj)
{
    std::vector<DocumentObject*> vec = {obj};
    return addObjects(vec);
}

std::vector<DocumentObject*> GroupExtension::addObjects(std::vector<DocumentObject*> objs)
{

    std::vector<DocumentObject*> added;
    std::vector<DocumentObject*> grp = Group.getValues();
    for (auto obj : objs) {

        if (!allowObject(obj)) {
            continue;
        }

        if (hasObject(obj)) {
            continue;
        }

        // only one group per object. Note that it is allowed to be in a group and geofeaturegroup.
        // However, getGroupOfObject() returns only normal groups, no GeoFeatureGroups. Hence this
        // works.
        auto* group = App::GroupExtension::getGroupOfObject(obj);
        if (group && group != getExtendedObject()) {
            group->getExtensionByType<App::GroupExtension>()->removeObject(obj);
        }

        // if we are in a geofeaturegroup we need to ensure the object is too
        auto geogrp = GeoFeatureGroupExtension::getGroupOfObject(getExtendedObject());
        auto objgrp = GeoFeatureGroupExtension::getGroupOfObject(obj);
        if (geogrp != objgrp) {
            // what to do depends on if we are in  geofeature group or not
            if (geogrp) {
                geogrp->getExtensionByType<GeoFeatureGroupExtension>()->addObject(obj);
            }
            else {
                objgrp->getExtensionByType<GeoFeatureGroupExtension>()->removeObject(obj);
            }
        }

        grp.push_back(obj);
        added.push_back(obj);
    }

    Group.setValues(grp);

    return added;
}

std::vector<DocumentObject*> GroupExtension::setObjects(std::vector<DocumentObject*> obj)
{

    Group.setValues(std::vector<DocumentObject*>());
    return addObjects(obj);
}

std::vector<DocumentObject*> GroupExtension::removeObject(DocumentObject* obj)
{
    std::vector<DocumentObject*> vec = {obj};
    return removeObjects(vec);
}

std::vector<DocumentObject*> GroupExtension::removeObjects(std::vector<DocumentObject*> objs)
{

    const std::vector<DocumentObject*>& grp = Group.getValues();
    std::vector<DocumentObject*> newGrp = grp;
    std::vector<DocumentObject*> removed;

    std::vector<DocumentObject*>::iterator end = newGrp.end();
    for (auto obj : objs) {
        auto res = std::remove(newGrp.begin(), end, obj);
        if (res != end) {
            end = res;
            removed.push_back(obj);
        }
    }

    newGrp.erase(end, newGrp.end());
    if (grp.size() != newGrp.size()) {
        Group.setValues(newGrp);
    }

    return removed;
}

void GroupExtension::removeObjectsFromDocument()
{
    while (Group.getSize() > 0) {
        // Remove the objects step by step because it can happen
        // that an object is part of several groups and thus a
        // double destruction could be possible
        const std::vector<DocumentObject*>& grp = Group.getValues();
        removeObjectFromDocument(grp.front());
    }
}

void GroupExtension::removeObjectFromDocument(DocumentObject* obj)
{
    // check that object is not invalid
    if (!obj || !obj->isAttachedToDocument()) {
        return;
    }

    // remove all children
    if (obj->hasExtension(GroupExtension::getExtensionClassTypeId())) {
        GroupExtension* grp = static_cast<GroupExtension*>(
            obj->getExtension(GroupExtension::getExtensionClassTypeId()));

        // recursive call to remove all subgroups
        grp->removeObjectsFromDocument();
    }

    getExtendedObject()->getDocument()->removeObject(obj->getNameInDocument());
}

DocumentObject* GroupExtension::getObject(const char* Name) const
{
    DocumentObject* obj = getExtendedObject()->getDocument()->getObject(Name);
    if (obj && hasObject(obj)) {
        return obj;
    }
    return nullptr;
}

bool GroupExtension::hasObject(const DocumentObject* obj, bool recursive) const
{
    return hasObject(obj, recursive, true);
}

bool GroupExtension::hasObject(
    const DocumentObject* obj,
    bool recursive,
    bool followLinkGroups
) const
{
    if (obj == getExtendedObject()) {
        return false;
    }

    try {
        std::vector<const DocumentObject*> history;
        if (recursive) {
            history.push_back(getExtendedObject());
        }
        const std::vector<DocumentObject*>& grp = Group.getValues();
        for (auto child : grp) {

            if (!child) {
                continue;
            }

            if (child == obj) {
                return true;
            }
            if (child == getExtendedObject()) {
                throw Base::RuntimeError(
                    "Cyclic dependencies detected: Search cannot be performed");
            }
            if (recursive && recursiveHasObject(obj, child, history, followLinkGroups)) {
                return true;
            }
        }

        return false;
    }
    catch (const Base::RuntimeError& e) {
        e.reportException();
        return false;
    }
}

bool GroupExtension::recursiveHasObject(
    const DocumentObject* obj,
    const DocumentObject* child,
    std::vector<const DocumentObject*>& history,
    bool followLinkGroups
)
{
    if (!followLinkGroups && child->isDerivedFrom<App::LinkGroup>()) {
        return false;
    }
    const auto* group = child->getExtensionByType<GroupExtension>(true);
    const auto* link = child->getExtensionByType<LinkBaseExtension>(true);
    if (!group && !link) {
        return false;
    }

    // the purpose is to prevent infinite recursion when groups or links form a cyclic graph. To do
    // this we store every container we processed on the current branch of the tree, and if we reach
    // an already processed container we know that it is not a tree but a cycle.
    if (std::ranges::find(history, child) != history.end()) {
        throw Base::RuntimeError("Cyclic dependencies detected: Search cannot be performed");
    }

    history.push_back(child);

    if (group) {
        // we use hasObject without recursion to allow override in derived classes
        if (group->hasObject(obj, false)) {
            return true;
        }

        // we checked for the searched object already with hasObject and did not find it, now we
        // need to do the same for all subgroups and link children
        for (auto subChild : group->Group.getValues()) {
            if (!subChild) {
                continue;
            }
            if (recursiveHasObject(obj, subChild, history, followLinkGroups)) {
                return true;
            }
        }
    }

    if (link) {
        if (const auto* plainGroup = link->linkedPlainGroup()) {
            if (recursiveHasObject(
                    obj,
                    plainGroup->getExtendedObject(),
                    history,
                    followLinkGroups
                )) {
                return true;
            }
        }

        for (auto element : link->_getElementListValue()) {
            if (!element) {
                continue;
            }
            if (element == obj || recursiveHasObject(obj, element, history, followLinkGroups)) {
                return true;
            }
        }
    }

    history.pop_back();
    return false;
}

bool GroupExtension::isChildOf(const GroupExtension* group, bool recursive) const
{
    return group->hasObject(getExtendedObject(), recursive);
}

const std::vector<DocumentObject*>& GroupExtension::getObjects() const
{
    return Group.getValues();
}

std::vector<DocumentObject*> GroupExtension::getObjectsOfType(const Base::Type& typeId) const
{
    std::vector<DocumentObject*> type;
    const std::vector<DocumentObject*>& grp = Group.getValues();
    for (auto it : grp) {
        if (it->isDerivedFrom(typeId)) {
            type.push_back(it);
        }
    }

    return type;
}

int GroupExtension::countObjectsOfType(const Base::Type& typeId) const
{
    int type = 0;
    const std::vector<DocumentObject*>& grp = Group.getValues();
    for (auto it : grp) {
        if (it->isDerivedFrom(typeId)) {
            type++;
        }
    }

    return type;
}

DocumentObject* GroupExtension::getGroupOfObject(const DocumentObject* obj)
{
    // note that we return here only Groups, but nothing derived from it, e.g. no GeoFeatureGroups.
    // That is important as there are clear differences between groups/geofeature groups (e.g. an
    // object can be in only one group, and only one geofeaturegroup, however, it can be in both at
    // the same time)
    for (auto o : obj->getInList()) {
        Extension* ext = o->getExtension(GroupExtension::getExtensionClassTypeId(), false, true);
        if (!ext) {
            ext = o->getExtension(GroupExtensionPython::getExtensionClassTypeId(), false, true);
        }
        if (ext) {
            auto grp = static_cast<GroupExtension*>(ext)->Group.getValues();
            if (std::find(grp.begin(), grp.end(), obj) != grp.end()) {
                return o;
            }
        }
    }

    return nullptr;
}

PyObject* GroupExtension::getExtensionPyObject()
{

    if (ExtensionPythonObject.is(Py::_None())) {
        // ref counter is set to 1
        auto grp = new GroupExtensionPy(this);
        ExtensionPythonObject = Py::Object(grp, true);
    }
    return Py::new_reference_to(ExtensionPythonObject);
}

void GroupExtension::extensionOnChanged(const Property* p)
{
    auto owner = getExtendedObject();

    // objects are only allowed in a single group.
    if (p == &Group && !Group.testStatus(Property::User3)) {
        if (!owner->isRestoring() && !owner->getDocument()->isPerformingTransaction()) {
            bool error = false;
            auto corrected = Group.getValues();
            for (auto obj : Group.getValues()) {

                // we have already set the obj into the group, so in a case of multiple groups
                // getGroupOfObject would return anyone of it and hence it is possible that we miss
                // an error. We need a custom check
                auto list = obj->getInList();
                for (auto in : list) {
                    auto ext = in->getExtension(GroupExtension::getExtensionClassTypeId(), false, true);
                    if (ext && (in != getExtendedObject())) {
                        auto grp = static_cast<GroupExtension*>(ext)->Group.getValues();
                        if (std::find(grp.begin(), grp.end(), obj) != grp.end()) {
                            error = true;
                            corrected.erase(std::remove(corrected.begin(), corrected.end(), obj),
                                            corrected.end());
                        }
                    }
                }
            }

            // if an error was found we need to correct the values and inform the user
            if (error) {
                Base::ObjectStatusLocker<Property::Status, Property> guard(Property::User3, &Group);
                Group.setValues(corrected);
                throw Base::RuntimeError("Object can only be in a single Group");
            }
        }
    }

    if (p == &Group) {
        _Conns.clear();
        for (auto obj : Group.getValue()) {
            if (obj && obj->isAttachedToDocument()) {
                // NOLINTBEGIN
                _Conns[obj] = obj->signalChanged.connect(
                    std::bind(&GroupExtension::slotChildChanged, this, sp::_1, sp::_2));
                // NOLINTEND
            }
        }
    }
    else if (p == &owner->Visibility) {
        if (!_togglingVisibility && !owner->isRestoring()
            && !owner->getDocument()->isPerformingTransaction()) {
            bool touched = false;
            bool vis = owner->Visibility.getValue();
            Base::FlagToggler<> guard(_togglingVisibility);
            for (auto obj : Group.getValues()) {
                if (obj && obj->getNameInDocument() && obj->Visibility.getValue() != vis) {
                    touched = true;
                    obj->Visibility.setValue(vis);
                }
            }
            if (touched) {
                Base::ObjectStatusLocker<Property::Status, Property> guard(
                    Property::Output,
                    &_GroupTouched
                );
                // Temporary set the Property::Output on _GroupTouched, so that
                // it does not touch the owner object, but still signal
                // Part::Feature shape cache update.
                _GroupTouched.touch();
            }
        }
    }

    App::Extension::extensionOnChanged(p);
}

void GroupExtension::slotChildChanged(const DocumentObject& obj, const Property& prop)
{
    if (&prop == &obj.Visibility && !_togglingVisibility) {
        // Same-thread object signal during replay. Touching the group from
        // here re-enters document observers while transactions are refused.
        if (auto* document = obj.getDocument();
            document && document->collaborationNotificationsReplaying()) {
            return;
        }
        _GroupTouched.touch();
    }
}

bool GroupExtension::extensionGetSubObject(DocumentObject*& ret,
                                           const char* subname,
                                           PyObject** pyObj,
                                           Base::Matrix4D* mat,
                                           bool /*transform*/,
                                           int depth) const
{
    const char* dot;
    if (!subname || *subname == 0) {
        auto obj = freecad_cast<const DocumentObject*>(getExtendedContainer());
        ret = const_cast<DocumentObject*>(obj);
        return true;
    }
    dot = strchr(subname, '.');
    if (!dot) {
        return false;
    }
    if (subname[0] != '$') {
        ret = Group.findUsingMap(std::string(subname, dot));
    }
    else {
        std::string name = std::string(subname + 1, dot);
        for (auto child : Group.getValues()) {
            if (name == child->Label.getStrValue()) {
                ret = child;
                break;
            }
        }
    }
    if (!ret) {
        return false;
    }
    return ret->getSubObject(dot + 1, pyObj, mat, true, depth + 1);
}

bool GroupExtension::extensionGetSubObjects(std::vector<std::string>& ret, int) const
{
    for (auto obj : Group.getValues()) {
        if (obj && obj->isAttachedToDocument()) {
            ret.push_back(std::string(obj->getNameInDocument()) + '.');
        }
    }
    return true;
}

App::DocumentObjectExecReturn* GroupExtension::extensionExecute()
{
    // This touch property is for propagating changes to upper group
    _GroupTouched.touch();
    return inherited::extensionExecute();
}

std::vector<App::DocumentObject*> GroupExtension::getAllChildren() const
{
    std::vector<DocumentObject*> res;
    std::set<DocumentObject*> rset;
    getAllChildren(res, rset);
    return res;
}

void GroupExtension::getAllChildren(std::vector<App::DocumentObject*>& res,
                                    std::set<App::DocumentObject*>& rset) const
{
    for (auto obj : Group.getValues()) {
        if (!obj || !obj->isAttachedToDocument()) {
            continue;
        }
        if (!rset.insert(obj).second) {
            continue;
        }
        res.push_back(obj);
        auto ext = obj->getExtensionByType<GroupExtension>(true, false);
        if (ext) {
            ext->getAllChildren(res, rset);
        }
    }
}


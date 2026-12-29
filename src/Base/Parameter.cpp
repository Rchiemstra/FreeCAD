// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2002 Jürgen Riegel <juergen.riegel@web.de>              *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU Library General Public License (LGPL)   *
 *   as published by the Free Software Foundation; either version 2 of     *
 *   the License, or (at your option) any later version.                   *
 *   for detail see the LICENCE text file.                                 *
 *                                                                         *
 *   FreeCAD is distributed in the hope that it will be useful,            *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with FreeCAD; if not, write to the Free Software        *
 *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
 *   USA                                                                   *
 *                                                                         *
 ***************************************************************************/


#include <algorithm>
#include <format>
#include <cassert>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <FCConfig.h>

#ifdef FC_OS_LINUX
# include <unistd.h>
#endif

#include <boost/algorithm/string.hpp>

#include "Parameter.h"
#include "ParameterSchema.h"
#include "Console.h"
#include "Exception.h"
#include "FileInfo.h"
#include "XMLParser.h"
#include "FileLock.h"
#include "Tools.h"

FC_LOG_LEVEL_INIT("Parameter", true, true)

using namespace Base;
namespace
{
constexpr int BASE = 10;
constexpr const char* PARAMETERS_TAG = "FCParameters";
constexpr const char* PARAM_GROUP_TAG = "FCParamGroup";
constexpr const char* BOOL_TAG = "FCBool";
constexpr const char* INT_TAG = "FCInt";
constexpr const char* UINT_TAG = "FCUInt";
constexpr const char* TEXT_TAG = "FCText";
constexpr const char* FLOAT_TAG = "FCFloat";

// Protect every tree and handle-map
// access, including across managers (copy/import can visit two trees recursively).
// GetGroupName() returns borrowed text and still requires external synchronization.
// Parent() returns a raw pointer whose lifetime is not protected by this mutex.
// Manager() returns a raw pointer whose lifetime is not protected by this mutex.
std::recursive_mutex parameterMutex;
thread_local std::vector<std::function<void()>>* parameterNotifications = nullptr;

class ParameterLock
{
public:
    ParameterLock()
        : lock(parameterMutex)
        , outermost(parameterNotifications == nullptr)
    {
        if (outermost) {
            parameterNotifications = &notifications;
        }
    }

    ~ParameterLock() noexcept(false)
    {
        if (!outermost) {
            return;
        }
        parameterNotifications = nullptr;
        lock.unlock();
        deliver();
        // Finish the batch even when a callback throws, but never replace an
        // exception already propagating from a tree operation or another callback.
        if (firstException && std::uncaught_exceptions() == 0) {
            std::rethrow_exception(firstException);
        }
    }

    void deliverBeforeRemoval()
    {
        if (!outermost || notifications.empty()) {
            return;
        }
        parameterNotifications = nullptr;
        lock.unlock();
        deliver();
        lock.lock();
        parameterNotifications = &notifications;
    }

    ParameterLock(const ParameterLock&) = delete;
    ParameterLock& operator=(const ParameterLock&) = delete;

private:
    void deliver()
    {
        // Destroy retained subjects outside the tree lock as well. Reentrant
        // parameter operations get their own batch while this one is in flight.
        auto batch = std::move(notifications);
        notifications.clear();
        for (auto& notify : batch) {
            try {
                notify();
            }
            catch (...) {
                if (!firstException) {
                    firstException = std::current_exception();
                }
            }
        }
    }

    std::exception_ptr firstException;
    std::unique_lock<std::recursive_mutex> lock;
    bool outermost;
    std::vector<std::function<void()>> notifications;
};

// The tree mutex protects storage while a destructor waits for it, but cannot
// prevent the last unref on another thread. Atomically retain only positive counts.
template<class T>
std::shared_ptr<T> retainParameter(T* object)
{
    if (!object || !object->tryRef()) {
        return {};
    }
    return std::shared_ptr<T>(object, [](T* retained) { retained->unref(); });
}

// Copy payloads and retain their subjects until the outermost tree operation has
// unlocked. A callback may synchronously wait for another thread to use parameters.
void notifyParameter(ParameterGrp* group, const char* name)
{
    auto manager = retainParameter(group->Manager());
    if (group->Manager() && !manager) {
        return;
    }
    if (auto retained = retainParameter(group)) {
        parameterNotifications->emplace_back([manager, group = retained, name = std::string(name)] {
            group->Notify(name.c_str());
        });
    }
}

void warnParameter(std::string message)
{
    parameterNotifications->emplace_back([message = std::move(message)] {
        FC_WARN(message);
    });
}
// Empty strings denote removal in the XMLElement API. Keep the existing
// nullable signal payloads for observers that distinguish removal from a value.
void queueChange(ParameterGrp* subject, ParameterGrp::ParamType type,
                 std::optional<std::string> name, std::optional<std::string> value)
{
    auto manager = retainParameter(subject->Manager());
    if (!manager) {
        return;
    }
    if (auto group = retainParameter(subject)) {
        parameterNotifications->emplace_back([manager, group, type, name = std::move(name),
                                              value = std::move(value)] {
            manager->signalParamChanged(
                group.get(), type, name ? name->c_str() : nullptr, value ? value->c_str() : nullptr
            );
        });
    }
}
}  // namespace

ParameterGrp::ParameterGrp()
    : groupName("Root")
{}

ParameterGrp::ParameterGrp(Base::XMLElement& GroupNode, const std::string& name, ParameterGrp& Parent)
    : groupNode(&GroupNode)
    , parent(&Parent)
    , groupName(name)
    , manager(Parent.manager)
{
    assert(manager != nullptr);
    GroupNode.attrs["Name"] = name;
}

ParameterGrp::~ParameterGrp()
{
    ParameterLock lock;
    manager = nullptr;
    // Cached groups may outlive the XML document and their manager.
    RebindGroupNodes(nullptr);
}

const char* ParameterGrp::GetGroupName() const
{
    ParameterLock lock;
    return groupName.c_str();
}


void ParameterGrp::copyTo(const Base::Reference<ParameterGrp>& Group)
{
    if (Group == this) {
        return;
    }

    // delete previous content
    Group->Clear(true);

    // copy all
    insertTo(Group);
}

void ParameterGrp::insertTo(const Base::Reference<ParameterGrp>& Group)
{
    ParameterLock lock;
    if (Group == this) {
        return;
    }
    for (const auto& group : GetGroups()) {
        group->insertTo(Group->GetGroup(group->groupName.c_str()));
    }
    for (const auto& it : GetASCIIMap()) {
        Group->SetASCII(it.first.c_str(), it.second);
    }
    for (const auto& it : GetBoolMap()) {
        Group->SetBool(it.first.c_str(), it.second);
    }
    for (const auto& it : GetIntMap()) {
        Group->SetInt(it.first.c_str(), it.second);
    }
    for (const auto& it : GetFloatMap()) {
        Group->SetFloat(it.first.c_str(), it.second);
    }
    for (const auto& it : GetUnsignedMap()) {
        Group->SetUnsigned(it.first.c_str(), it.second);
    }
}

void ParameterGrp::exportTo(const char* FileName)
{
    auto Mngr = ParameterManager::Create();

    Mngr->CreateDocument();

    // copy all into the new document
    insertTo(Base::Reference<ParameterGrp>(Mngr));

    Mngr->SaveDocument(FileName);
}

void ParameterGrp::insert(const char* FileName)
{
    auto Mngr = ParameterManager::Create();

    if (Mngr->LoadDocument(FileName) != 1) {
        throw FileException("ParameterGrp::insert() cannot load document", FileName);
    }

    Mngr->insertTo(Base::Reference<ParameterGrp>(this));
}

void ParameterGrp::importFrom(const char* FileName)
{
    auto Mngr = ParameterManager::Create();

    if (Mngr->LoadDocument(FileName) != 1) {
        throw FileException("ParameterGrp::import() cannot load document", FileName);
    }

    Mngr->copyTo(Base::Reference<ParameterGrp>(this));
}

void ParameterGrp::revert(const Base::Reference<ParameterGrp>& Group)
{
    ParameterLock lock;
    if (Group == this) {
        return;
    }

    for (auto& grp : Group->GetGroups()) {
        if (HasGroup(grp->groupName.c_str())) {
            GetGroup(grp->groupName.c_str())->revert(grp);
        }
    }

    for (const auto& v : Group->GetASCIIMap()) {
        if (GetASCII(v.first.c_str(), v.second.c_str()) == v.second) {
            RemoveASCII(v.first.c_str());
        }
    }

    for (const auto& v : Group->GetBoolMap()) {
        if (GetBool(v.first.c_str(), v.second) == v.second) {
            RemoveBool(v.first.c_str());
        }
    }

    for (const auto& v : Group->GetIntMap()) {
        if (GetInt(v.first.c_str(), v.second) == v.second) {
            RemoveInt(v.first.c_str());
        }
    }

    for (const auto& v : Group->GetUnsignedMap()) {
        if (GetUnsigned(v.first.c_str(), v.second) == v.second) {
            RemoveUnsigned(v.first.c_str());
        }
    }

    for (const auto& v : Group->GetFloatMap()) {
        if (GetFloat(v.first.c_str(), v.second) == v.second) {
            RemoveFloat(v.first.c_str());
        }
    }
}

const Base::XMLElement* ParameterGrp::GetRootNode() const
{
    if (detached && parent && !clearing) {
        parent->GetOrCreateGroup(groupName);
    }
    return this->groupNode;
}

Base::XMLElement* ParameterGrp::GetRootNode()
{
    return const_cast<Base::XMLElement*>(const_cast<const ParameterGrp*>(this)->GetRootNode());
}

void ParameterGrp::RebindGroupNodes(Base::XMLElement* root)
{
    for (auto& [name, group] : groupMap) {
        Base::XMLElement* node = nullptr;
        if (root) {
            for (const auto& child : root->children) {
                if (child->tag == PARAM_GROUP_TAG && child->attrs.contains("Name")
                    && child->attrs.at("Name") == name) {
                    node = child.get();
                    break;
                }
            }
        }

        group->groupNode = node;
        group->detached = node == nullptr;
        if (!manager) {
            group->parent = nullptr;
            group->manager = nullptr;
        }
        group->RebindGroupNodes(node);
    }
}

Base::XMLElement* ParameterGrp::CreateElement(
    Base::XMLElement* start,
    const std::string& Type,
    const std::string& Name
)
{
    if (start->tag != PARAM_GROUP_TAG && start->tag != PARAMETERS_TAG) {
        throw Base::TypeError(
            std::format("CreateElement: {} cannot have the element {} of type {}\n", start->tag, Name, Type)
        );
    }

    auto newElement = std::make_unique<XMLElement>();
    newElement->tag = Type;
    newElement->attrs = {{"Name", Name}};
    start->children.emplace_back(std::move(newElement));
    return start->children.back().get();
}

Base::Reference<ParameterGrp> ParameterGrp::GetGroup(const char* Name)
{
    ParameterLock lock;
    if (!Name) {
        throw Base::ValueError("Empty group name");
    }
    std::string_view NameView(Name);
    if (NameView.empty()) {
        throw Base::ValueError("Empty group name");
    }

    Base::Reference<ParameterGrp> hGrp = this;
    std::string_view path = NameView;
    while (!path.empty()) {
        const auto pos = path.find('/');
        auto token = path.substr(0, pos);

        // trim
        const auto first = token.find_first_not_of(" \t\n\r");
        const auto last = token.find_last_not_of(" \t\n\r");

        if (first != std::string_view::npos) {
            token = token.substr(first, last - first + 1);
            auto nextGroup = hGrp->GetOrCreateGroup(std::string(token));
            if (!nextGroup.isValid()) {
                return {};
            }
            hGrp = nextGroup;
        }

        if (pos == std::string_view::npos) {
            break;
        }

        path.remove_prefix(pos + 1);
    }

    if (hGrp == this) {
        throw Base::ValueError("Empty group name");
    }
    return hGrp;
}

Base::Reference<ParameterGrp> ParameterGrp::GetOrCreateGroup(const std::string& Name)
{
    if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
        if (!manager) {
            warnParameter(std::format("Adding group {} in an orphan group {}", Name, groupName));
        }
        else if (clearing) {
            warnParameter(std::format("Adding group {} while clearing {}", Name, GetPath()));
        }
    }
    if (clearing || !GetRootNode()) {
        return {};
    }

    if (groupMap.contains(Name) && groupMap[Name].isValid() && !groupMap[Name]->detached) {
        return groupMap[Name];
    }

    Base::XMLElement* pcTemp = FindElement(GetRootNode(), PARAM_GROUP_TAG, Name);
    const bool created = !pcTemp;
    if (!pcTemp) {
        Base::XMLElement* newGroup = CreateElement(GetRootNode(), PARAM_GROUP_TAG, Name);
        pcTemp = newGroup;
    }

    // Reattach group
    if (groupMap.contains(Name) && groupMap[Name]->detached) {
        groupMap[Name]->groupNode = pcTemp;
        groupMap[Name]->detached = false;
    }

    // create and register handle
    if (!groupMap.contains(Name) || !groupMap[Name].isValid()) {
        auto rParamGrp = Base::Reference<ParameterGrp>(new ParameterGrp(*pcTemp, Name, *this));
        groupMap[Name] = rParamGrp;
    }

    if (created && !detached) {
        NotifyChange(ParamType::FCGroup, Name, Name);
    }

    return groupMap[Name];
}

std::string ParameterGrp::GetPath() const
{
    ParameterLock lock;
    std::string path;
    if (parent && parent != manager) {
        path = parent->GetPath();
    }
    if (!path.empty() && !groupName.empty()) {
        path += "/";
    }
    path += groupName;
    return path;
}


std::vector<Base::Reference<ParameterGrp>> ParameterGrp::GetGroups()
{
    ParameterLock lock;
    std::vector<Base::Reference<ParameterGrp>> vrParamGrp;
    auto groups = FindAllElements(GetRootNode(), PARAM_GROUP_TAG);
    vrParamGrp.reserve(groups.size());
    for (const auto& it : groups) {
        auto group = GetOrCreateGroup(it->attrs["Name"]);
        if (group.isValid()) {
            vrParamGrp.push_back(group);
        }
    }

    return vrParamGrp;
}

/// test if this group is empty
bool ParameterGrp::IsEmpty() const
{
    ParameterLock lock;
    const auto* root = GetRootNode();
    return !root || root->children.empty();
}

/// test if a special sub group is in this group
bool ParameterGrp::HasGroup(const char* Name) const
{
    ParameterLock lock;
    const auto it = groupMap.find(Name);
    if (it != groupMap.end() && it->second.isValid()) {
        return true;
    }

    return FindElement(GetRootNode(), PARAM_GROUP_TAG, Name);
}

const char* ParameterGrp::TypeName(ParamType Type)
{
    switch (Type) {
        case ParamType::FCBool:
            return BOOL_TAG;
        case ParamType::FCInt:
            return INT_TAG;
        case ParamType::FCUInt:
            return UINT_TAG;
        case ParamType::FCText:
            return TEXT_TAG;
        case ParamType::FCFloat:
            return FLOAT_TAG;
        case ParamType::FCGroup:
            return PARAM_GROUP_TAG;
        default:
            return nullptr;
    }
}

ParameterGrp::ParamType ParameterGrp::TypeValue(const char* Name)
{
    if (Name) {
        if (boost::equals(Name, BOOL_TAG)) {
            return ParamType::FCBool;
        }
        if (boost::equals(Name, INT_TAG)) {
            return ParamType::FCInt;
        }
        if (boost::equals(Name, UINT_TAG)) {
            return ParamType::FCUInt;
        }
        if (boost::equals(Name, TEXT_TAG)) {
            return ParamType::FCText;
        }
        if (boost::equals(Name, FLOAT_TAG)) {
            return ParamType::FCFloat;
        }
        if (boost::equals(Name, PARAM_GROUP_TAG)) {
            return ParamType::FCGroup;
        }
    }
    return ParamType::FCInvalid;
}

void ParameterGrp::SetAttribute(ParamType Type, const char* Name, const char* Value)
{
    switch (Type) {
        case ParamType::FCBool:
        case ParamType::FCInt:
        case ParamType::FCUInt:
        case ParamType::FCFloat:
            SetAttributeInternal(Type, Name, Value);
            break;
        case ParamType::FCText:
            SetASCII(Name, Value);
            break;
        case ParamType::FCGroup:
            RenameGrp(Name, Value);
            break;
        default:
            break;
    }
}

const char* ParameterGrp::GetAttribute(
    ParamType Type,
    const char* Name,
    std::string& Value,
    const char* Default
) const
{
    ParameterLock lock;
    const char* T = TypeName(Type);
    if (!T) {
        Value = Default ? Default : "";
        return Value.c_str();
    }

    auto pcElem = FindElement(GetRootNode(), T, Name);
    if (!pcElem) {
        Value = Default ? Default : "";
        return Value.c_str();
    }

    if (Type == ParamType::FCText) {
        Value = GetASCII(Name, Default);
    }
    else if (Type != ParamType::FCGroup) {
        Value = pcElem->attrs.at("Value");
    }
    return Value.c_str();
}

std::vector<std::pair<std::string, std::string>> ParameterGrp::GetAttributeMap(
    ParamType Type,
    const char* sFilter
) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, std::string>> res;

    const char* typeName = TypeName(Type);
    if (!typeName) {
        return res;
    }

    std::string Name;

    for (const auto& element : FindAllElements(GetRootNode(), typeName)) {
        Name = element->attrs["Name"];
        // check on filter condition
        if (!sFilter || Name.find(sFilter) != std::string::npos) {
            if (Type == ParamType::FCGroup) {
                res.emplace_back(Name, "");
            }
            else if (Type == ParamType::FCText) {
                res.emplace_back(Name, GetASCII(Name.c_str()));
            }
            else {
                res.emplace_back(Name, element->attrs["Value"]);
            }
        }
    }
    return res;
}

void ParameterGrp::RemoveAttribute(ParamType Type, const char* Name)
{
    switch (Type) {
        case ParamType::FCBool:
            RemoveBool(Name);
            break;
        case ParamType::FCInt:
            RemoveInt(Name);
            break;
        case ParamType::FCUInt:
            RemoveUnsigned(Name);
            break;
        case ParamType::FCText:
            RemoveASCII(Name);
            break;
        case ParamType::FCFloat:
            RemoveFloat(Name);
            break;
        case ParamType::FCGroup:
            RemoveGrp(Name);
            break;
        default:
            break;
    }
}

void ParameterGrp::NotifyChange(ParamType Type, const std::string& Name, const std::string& Value)
{
    queueChange(this, Type, Name, Value);
}

void ParameterGrp::SetAttributeInternal(ParamType T, const std::string& Name, const std::string& Value)
{
    ParameterLock lock;
    const char* Type = TypeName(T);
    if (!Type) {
        return;
    }
    if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
        if (!manager) {
            warnParameter(std::format("Setting attribute {}:{} in an orphan group {}", Type, Name, groupName));
        }
        else if (clearing) {
            warnParameter(std::format("Adding attribute {}:{} while clearing {}", Type, Name, GetPath()));
        }
    }
    if (clearing || !GetRootNode()) {
        return;
    }

    Base::XMLElement* pcElem = FindOrCreateElement(GetRootNode(), Type, Name);
    if (!pcElem->attrs.contains("Value") || pcElem->attrs.at("Value") != Value) {
        pcElem->attrs["Value"] = Value;
        NotifyChange(T, Name, Value);
    }

    // For backward compatibility, old observer gets notified regardless of
    // value changes or not.
    notifyParameter(this, Name.c_str());
}

bool ParameterGrp::GetBool(const char* Name, bool bPreset) const
{
    ParameterLock lock;
    const Base::XMLElement* pcElem = FindElement(GetRootNode(), BOOL_TAG, Name);
    return pcElem ? pcElem->attrs.at("Value") == "1" : bPreset;
}

void ParameterGrp::SetBool(const char* Name, bool bValue)
{
    SetAttributeInternal(ParamType::FCBool, Name, bValue ? "1" : "0");
}

std::vector<bool> ParameterGrp::GetBools(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<bool> vrValues;
    for (const auto& group : FindAllElements(GetRootNode(), BOOL_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.push_back(group->attrs.at("Value") == "1");
        }
    }
    return vrValues;
}

std::vector<std::pair<std::string, bool>> ParameterGrp::GetBoolMap(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, bool>> vrValues;
    for (const auto& group : FindAllElements(GetRootNode(), BOOL_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(name, group->attrs.at("Value") == "1");
        }
    }

    return vrValues;
}

long ParameterGrp::GetInt(const char* Name, long lPreset) const
{
    ParameterLock lock;
    const Base::XMLElement* pcElem = FindElement(GetRootNode(), INT_TAG, Name);
    return pcElem ? atol(pcElem->attrs.at("Value").c_str()) : lPreset;
}

void ParameterGrp::SetInt(const char* Name, long lValue)
{
    std::string buf = std::to_string(lValue);
    SetAttributeInternal(ParamType::FCInt, Name, buf);
}

std::vector<long> ParameterGrp::GetInts(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<long> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), INT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(atol(group->attrs.at("Value").c_str()));
        }
    }

    return vrValues;
}

std::vector<std::pair<std::string, long>> ParameterGrp::GetIntMap(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, long>> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), INT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(name, atol(group->attrs.at("Value").c_str()));
        }
    }

    return vrValues;
}

unsigned long ParameterGrp::GetUnsigned(const char* Name, unsigned long lPreset) const
{
    ParameterLock lock;
    const Base::XMLElement* pcElem = FindElement(GetRootNode(), UINT_TAG, Name);
    return pcElem ? strtoul(pcElem->attrs.at("Value").c_str(), nullptr, ::BASE) : lPreset;
}

void ParameterGrp::SetUnsigned(const char* Name, unsigned long lValue)
{
    std::string buf = std::to_string(lValue);
    SetAttributeInternal(ParamType::FCUInt, Name, buf);
}

std::vector<unsigned long> ParameterGrp::GetUnsigneds(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<unsigned long> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), UINT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(strtoul(group->attrs.at("Value").c_str(), nullptr, ::BASE));
        }
    }

    return vrValues;
}

std::vector<std::pair<std::string, unsigned long>> ParameterGrp::GetUnsignedMap(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, unsigned long>> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), UINT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(name, strtoul(group->attrs.at("Value").c_str(), nullptr, ::BASE));
        }
    }

    return vrValues;
}

double ParameterGrp::GetFloat(const char* Name, double dPreset) const
{
    ParameterLock lock;
    const Base::XMLElement* pcElem = FindElement(GetRootNode(), FLOAT_TAG, Name);
    return pcElem ? atof(pcElem->attrs.at("Value").c_str()) : dPreset;
}

void ParameterGrp::SetFloat(const char* Name, double dValue)
{
    // use 12 digits after the decimal point instead of the default 6
    // to handle values < 1.0e-6
    std::string buf = std::format("{:.12f}", dValue);
    SetAttributeInternal(ParamType::FCFloat, Name, buf);
}

std::vector<double> ParameterGrp::GetFloats(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<double> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), FLOAT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(atof(group->attrs.at("Value").c_str()));
        }
    }

    return vrValues;
}

std::vector<std::pair<std::string, double>> ParameterGrp::GetFloatMap(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, double>> vrValues;

    for (const auto& group : FindAllElements(GetRootNode(), FLOAT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(name, atof(group->attrs.at("Value").c_str()));
        }
    }

    return vrValues;
}


void ParameterGrp::SetASCII(const char* Name, const char* sValue)
{
    if (!sValue) {
        sValue = "";
    }

    ParameterLock lock;
    if (FC_LOG_INSTANCE.isEnabled(FC_LOGLEVEL_LOG)) {
        if (!manager) {
            warnParameter(std::format("Setting attribute FCText:{} in an orphan group {}", Name, groupName));
        }
        else if (clearing) {
            warnParameter(std::format("Adding attribute FCText:{} while clearing {}", Name, GetPath()));
        }
    }
    if (clearing || !GetRootNode()) {
        return;
    }

    Base::XMLElement* pcElem = FindElement(GetRootNode(), TEXT_TAG, Name);
    const bool created = !pcElem;
    if (created) {
        pcElem = CreateElement(GetRootNode(), TEXT_TAG, Name);
    }
    if (created || pcElem->content != sValue) {
        pcElem->content = sValue;
        NotifyChange(ParamType::FCText, Name, sValue);
    }
    notifyParameter(this, Name);
}

std::string ParameterGrp::GetASCII(const char* Name, const char* pPreset) const
{
    ParameterLock lock;
    const Base::XMLElement* pcElem = FindElement(GetRootNode(), TEXT_TAG, Name);
    std::string preset = (pPreset ? std::string(pPreset) : "");  // Avoid conversion of nullptr to
                                                                 // std::string
    return pcElem ? pcElem->content : preset;
}

std::vector<std::string> ParameterGrp::GetASCIIs(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::string> vrValues;
    for (const auto& group : FindAllElements(GetRootNode(), TEXT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(group->content);
        }
    }

    return vrValues;
}

std::vector<std::pair<std::string, std::string>> ParameterGrp::GetASCIIMap(const char* sFilter) const
{
    ParameterLock lock;
    std::vector<std::pair<std::string, std::string>> vrValues;
    for (const auto& group : FindAllElements(GetRootNode(), TEXT_TAG)) {
        std::string name = group->attrs.at("Name");
        if (!sFilter || name.find(sFilter) != std::string::npos) {
            vrValues.emplace_back(name, group->content);
        }
    }
    return vrValues;
}

//**************************************************************************
// Access methods

void ParameterGrp::RemoveASCII(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    for (size_t i = 0; i < GetRootNode()->children.size(); i++) {
        if (GetRootNode()->children[i]->tag == TEXT_TAG
            && GetRootNode()->children[i]->attrs.at("Name") == Name) {
            GetRootNode()->children.erase(GetRootNode()->children.begin() + static_cast<int>(i));
            queueChange(this, ParamType::FCText, Name, std::nullopt);
            notifyParameter(this, Name);
            return;
        }
    }
}

void ParameterGrp::RemoveBool(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    for (size_t i = 0; i < GetRootNode()->children.size(); i++) {
        if (GetRootNode()->children[i]->tag == BOOL_TAG
            && GetRootNode()->children[i]->attrs.at("Name") == Name) {
            GetRootNode()->children.erase(GetRootNode()->children.begin() + static_cast<int>(i));
            queueChange(this, ParamType::FCBool, Name, std::nullopt);
            notifyParameter(this, Name);
            return;
        }
    }
}


void ParameterGrp::RemoveFloat(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    for (size_t i = 0; i < GetRootNode()->children.size(); i++) {
        if (GetRootNode()->children[i]->tag == FLOAT_TAG
            && GetRootNode()->children[i]->attrs.at("Name") == Name) {
            GetRootNode()->children.erase(GetRootNode()->children.begin() + static_cast<int>(i));
            queueChange(this, ParamType::FCFloat, Name, std::nullopt);
            notifyParameter(this, Name);
            return;
        }
    }
}

void ParameterGrp::RemoveInt(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    for (size_t i = 0; i < GetRootNode()->children.size(); i++) {
        if (GetRootNode()->children[i]->tag == INT_TAG
            && GetRootNode()->children[i]->attrs.at("Name") == Name) {
            GetRootNode()->children.erase(GetRootNode()->children.begin() + static_cast<int>(i));
            queueChange(this, ParamType::FCInt, Name, std::nullopt);
            notifyParameter(this, Name);
            return;
        }
    }
}

void ParameterGrp::RemoveUnsigned(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    for (size_t i = 0; i < GetRootNode()->children.size(); i++) {
        if (GetRootNode()->children[i]->tag == UINT_TAG
            && GetRootNode()->children[i]->attrs.at("Name") == Name) {
            GetRootNode()->children.erase(GetRootNode()->children.begin() + static_cast<int>(i));
            queueChange(this, ParamType::FCUInt, Name, std::nullopt);
            notifyParameter(this, Name);
            return;
        }
    }
}

Base::Color ParameterGrp::GetColor(const char* Name, Base::Color lPreset) const
{
    auto packed = GetUnsigned(Name, lPreset.getPackedValue());

    return Color(static_cast<uint32_t>(packed));
}

void ParameterGrp::SetColor(const char* Name, Base::Color lValue)
{
    SetUnsigned(Name, lValue.getPackedValue());
}

std::vector<Base::Color> ParameterGrp::GetColors(const char* sFilter) const
{
    auto packed = GetUnsigneds(sFilter);
    std::vector<Base::Color> result;

    std::ranges::transform(packed, std::back_inserter(result), [](const unsigned long lValue) {
        return Color(static_cast<uint32_t>(lValue));
    });

    return result;
}

std::vector<std::pair<std::string, Base::Color>> ParameterGrp::GetColorMap(const char* sFilter) const
{
    std::vector<std::pair<std::string, Base::Color>> result;
    for (const auto& color : GetUnsignedMap(sFilter)) {
        result.emplace_back(color.first, Color(static_cast<uint32_t>(color.second)));
    }
    return result;
}

void ParameterGrp::RemoveColor(const char* Name)
{
    RemoveUnsigned(Name);
}

void ParameterGrp::RemoveGrp(const char* Name)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return;
    }

    auto it = groupMap.find(Name);
    if (it == groupMap.end()) {
        return;
    }
    const bool remove = it->second->ShouldRemove();
    const auto removedGroup = it->second;
    removedGroup->Clear(false);
    if (auto* node = removedGroup->groupNode) {
        std::erase_if(GetRootNode()->children, [node](const auto& child) {
            return child.get() == node;
        });
        removedGroup->detached = true;
        removedGroup->groupNode = nullptr;
    }
    if (remove) {
        removedGroup->parent = nullptr;
        removedGroup->manager = nullptr;
        groupMap.erase(it);
    }

    // trigger observer
    notifyParameter(this, Name);
}

bool ParameterGrp::RenameGrp(const char* OldName, const char* NewName)
{
    ParameterLock lock;
    if (clearing || !GetRootNode()) {
        return false;
    }

    auto it = groupMap.find(OldName);
    if (it == groupMap.end()) {
        return false;
    }
    auto jt = groupMap.find(NewName);
    if (jt != groupMap.end()) {
        return false;
    }

    const std::string oldName(OldName);
    const std::string newName(NewName);
    // rename group handle and attribute
    groupMap[newName] = groupMap[oldName];
    groupMap.erase(oldName);
    groupMap[newName]->groupName = newName;
    if (auto* node = groupMap[newName]->groupNode) {
        node->attrs["Name"] = newName;
    }

    NotifyChange(ParamType::FCGroup, newName, oldName);
    return true;
}

void ParameterGrp::Clear(bool notify)
{
    ParameterLock lock;
    auto owner = retainParameter(manager);
    auto self = retainParameter(this);
    if (!self || !owner) {
        return;
    }
    // Deliver pre-removal callbacks while each group's ancestors are still intact.
    auto clear = [&](auto&& clear, ParameterGrp* group) -> void {
        if (group->clearing || group->detached) {
            return;
        }
        auto* node = group->GetRootNode();
        if (!node) {
            return;
        }
        Base::StateLocker guard(group->clearing);
        std::vector<std::pair<handle, bool>> children;
        for (const auto& [name, child] : group->groupMap) {
            const bool remove = child->ShouldRemove();
            children.emplace_back(child, remove);
        }

        queueChange(group, ParamType::FCGroup, std::nullopt, std::nullopt);
        lock.deliverBeforeRemoval();
        if (group->GetRootNode() != node) {
            return;
        }
        for (const auto& [child, remove] : children) {
            clear(clear, child);
            if (group->GetRootNode() != node) {
                return;
            }
            // A callback may have renamed or removed this child.
            auto it = group->groupMap.find(child->groupName);
            if (it == group->groupMap.end() || it->second != child) {
                continue;
            }
            child->detached = true;
            child->groupNode = nullptr;
            if (remove) {
                child->parent = nullptr;
                child->manager = nullptr;
                group->groupMap.erase(it);
            }
        }

        std::vector<std::pair<ParamType, std::string>> params;
        for (const auto& child : node->children) {
            const auto type = TypeValue(child->tag.c_str());
            if (type != ParamType::FCInvalid && type != ParamType::FCGroup) {
                params.emplace_back(type, child->attrs.at("Name"));
            }
        }
        node->children.clear();
        for (const auto& [type, name] : params) {
            queueChange(group, type, name, std::nullopt);
            if (notify) {
                notifyParameter(group, name.c_str());
            }
        }
        notifyParameter(group, "");
        lock.deliverBeforeRemoval();
    };
    clear(clear, this);
}

//**************************************************************************
// Access methods

bool ParameterGrp::ShouldRemove() const
{
    if (this->getRefCount() > 1) {
        return false;
    }

    return std::ranges::all_of(groupMap, [](const auto& it) { return it.second->ShouldRemove(); });
}

const Base::XMLElement* ParameterGrp::FindElement(
    const Base::XMLElement* start,
    const std::string& Type,
    const std::string& Name
) const
{
    if (!start) {
        return nullptr;
    }

    if (start->tag != PARAM_GROUP_TAG && start->tag != PARAMETERS_TAG) {
        warnParameter(std::format(
            "FindElement: {} cannot have the element {} of type {}\n",
            start->tag,
            Name,
            Type
        ));
        return nullptr;
    }

    for (const auto& childElem : start->children) {
        if (childElem->tag == Type
            && (Name.empty()
                || (childElem->attrs.contains("Name") && childElem->attrs.at("Name") == Name))) {
            return childElem.get();
        }
    }

    return nullptr;
}

Base::XMLElement* ParameterGrp::FindElement(
    const Base::XMLElement* Start,
    const std::string& Type,
    const std::string& Name
)
{
    return const_cast<Base::XMLElement*>(
        const_cast<const ParameterGrp*>(this)->FindElement(Start, Type, Name)
    );
}

std::vector<Base::XMLElement*> ParameterGrp::FindAllElements(
    const Base::XMLElement* start,
    const std::string& Type
) const
{
    std::vector<Base::XMLElement*> allElems;
    if (!start) {
        return allElems;
    }

    for (const auto& childElem : start->children) {
        if (childElem->tag == Type) {
            allElems.emplace_back(childElem.get());
        }
    }
    return allElems;
}

Base::XMLElement* ParameterGrp::FindOrCreateElement(
    Base::XMLElement* Start,
    const std::string& Type,
    const std::string& Name
)
{
    Base::XMLElement* pcElem = FindElement(Start, Type, Name);
    return pcElem ? pcElem : CreateElement(Start, Type, Name);
}


std::optional<std::string> ParameterGrp::FindAttribute(Base::XMLElement& Node, const std::string& Name) const
{
    if (auto it = Node.attrs.find(Name); it != Node.attrs.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<std::pair<ParameterGrp::ParamType, std::string>> ParameterGrp::GetParameterNames(
    const char* sFilter
) const
{
    ParameterLock lock;
    std::vector<std::pair<ParameterGrp::ParamType, std::string>> res;
    const auto* root = GetRootNode();
    if (!root) {
        return res;
    }

    for (const auto& childElem : root->children) {
        const auto type = TypeValue(childElem->tag.c_str());
        if (type == ParamType::FCInvalid || type == ParamType::FCGroup) {
            continue;
        }

        const auto name = childElem->attrs.find("Name");
        if (name != childElem->attrs.end()
            && (!sFilter || name->second.find(sFilter) != std::string::npos)) {
            res.emplace_back(type, name->second);
        }
    }
    return res;
}

void ParameterGrp::NotifyAll()
{
    ParameterLock lock;
    // get all ints and notify
    auto IntMap = GetIntMap();
    for (const auto& it : IntMap) {
        notifyParameter(this, it.first.c_str());
    }

    // get all booleans and notify
    auto BoolMap = GetBoolMap();
    for (const auto& it : BoolMap) {
        notifyParameter(this, it.first.c_str());
    }

    // get all Floats and notify
    auto FloatMap = GetFloatMap();
    for (const auto& it : FloatMap) {
        notifyParameter(this, it.first.c_str());
    }

    // get all strings and notify
    auto StringMap = GetASCIIMap();
    for (const auto& it : StringMap) {
        notifyParameter(this, it.first.c_str());
    }

    // get all uints and notify
    auto UIntMap = GetUnsignedMap();
    for (const auto& it : UIntMap) {
        notifyParameter(this, it.first.c_str());
    }
}

/** Destruction
 * complete destruction of the object
 */
ParameterManager::~ParameterManager()
{
    ParameterLock lock;
    manager = nullptr;
    RebindGroupNodes(nullptr);
    XMLDocument.reset();
}

ParameterManager::ParameterManager()
{
    manager = this;
}


Base::Reference<ParameterManager> ParameterManager::Create()
{
    auto mgr = new ParameterManager();
    mgr->CreateDocument();
    return mgr;
}

void ParameterManager::SetFileName(const std::string& name)
{
    ParameterLock lock;
    fileName = name;
}

bool ParameterManager::HasFileName() const
{
    ParameterLock lock;
    return fileName.has_value();
}


void ParameterManager::SetIgnoreSave(bool value)
{
    ParameterLock lock;
    gIgnoreSave = value;
}

bool ParameterManager::IgnoreSave() const
{
    ParameterLock lock;
    return gIgnoreSave;
}

namespace
{
/// Get the path we should use for a lockfile, given the original file that we want to work on.
/// Does *not* actually create the file, just the name.
std::string getLockFile(const Base::FileInfo& file)
{
    // The lock lives beside its file: a shared temp dir would let one user's lock block every other
    // user on the machine, and a bare basename would conflate same-named files in different places.
    // See Issue #32605.
    return file.filePath() + ".lock";
}

constexpr std::chrono::milliseconds lockTimeout {5000};

/// Try to get a lock: if we fail because the lock exists, then fail, return false. If we get the
/// lock, or we can't get a lock because the filesystem is read only, has no lock support, etc. then
/// continue for now, and the file operation itself will report any actual problem later.
bool lockOrProceedUnlocked(Base::FileLock& lock)
{
    return lock.tryLock(lockTimeout) || lock.lastFailure() != FileLock::Failure::Contended;
}
}  // namespace

//**************************************************************************
// Document handling

bool ParameterManager::LoadOrCreateDocument(const char* sFileName)
{
    Base::FileInfo file(sFileName);
    if (file.exists()) {
        this->LoadDocument(sFileName);
        return false;
    }

    CreateDocument();
    return true;
}

int ParameterManager::LoadDocument(const char* sFileName)
{
    Base::FileInfo file(sFileName);
    Base::FileLock lock(getLockFile(file));
    if (!lockOrProceedUnlocked(lock)) {
        // Continue with empty config
        CreateDocument();
        SetIgnoreSave(true);
        std::cerr << "File is locked for reading: " << sFileName << "\n";
        return 1;
    }

    try {
        auto document = Base::ParseXMLFile(Base::FileInfo::stringToPath(sFileName));
        if (!CheckDocument(*document)) {
            throw XMLBaseException("Malformed Parameter document: XSD validation failed");
        }

        auto rootIt = std::find_if(
            document->children.cbegin(),
            document->children.cend(),
            [](const auto& child) {
                const auto name = child->attrs.find("Name");
                return child->tag == PARAM_GROUP_TAG && name != child->attrs.end()
                    && name->second == "Root";
            }
        );
        if (rootIt == document->children.cend()) {
            throw XMLBaseException("Malformed Parameter document: Root group not found");
        }

        auto* root = rootIt->get();
        ParameterLock treeLock;
        RebindGroupNodes(root);
        this->XMLDocument = std::move(document);
    }
    catch (...) {
        if (file.exists()) {
            const auto backup = file.filePath() + ".bak";
            std::error_code error;
            std::filesystem::copy_file(
                Base::FileInfo::stringToPath(file.filePath()),
                Base::FileInfo::stringToPath(backup),
                std::filesystem::copy_options::overwrite_existing,
                error
            );
            if (error) {
                SetIgnoreSave(true);
                Base::Console().error(
                    "Cannot back up configuration file {}: {}. Saving is disabled.\n",
                    sFileName,
                    error.message()
                );
            }
            else {
                Base::Console().warning(
                    "Cannot load configuration file {}. Original saved to {}; "
                    "the configuration will be replaced when saving.\n",
                    sFileName,
                    backup
                );
            }
        }
        throw;
    }
    return 1;
}

void ParameterManager::SaveDocument(const char* sFileName) const
{
    try {
        Base::FileInfo file(sFileName);
        Base::FileLock lock(getLockFile(file));
        if (!lockOrProceedUnlocked(lock)) {
            std::cerr << "File is locked for writing: " << sFileName << "\n";
            return;
        }
        std::unique_ptr<XMLElement> snapshot;
        {
            ParameterLock treeLock;
            snapshot = XMLDocument->clone();
        }
        Base::SaveXMLFile(Base::FileInfo::stringToPath(sFileName), *snapshot);
    }
    catch (XMLBaseException& e) {
        std::cerr << "An error occurred during creation of output transcoder. Msg is:" << '\n'
                  << e.getMessage() << '\n';
    }
}

const std::string& ParameterManager::GetFileName() const
{
    ParameterLock lock;
    static const std::string _dummy;
    return fileName ? *fileName : _dummy;
}

int ParameterManager::LoadDocument()
{
    std::optional<std::string> name;
    {
        ParameterLock lock;
        name = fileName;
    }
    if (name) {
        return LoadDocument(name->c_str());
    }
    return -1;
}

bool ParameterManager::LoadOrCreateDocument()
{
    std::optional<std::string> name;
    {
        ParameterLock lock;
        name = fileName;
    }
    if (name) {
        return LoadOrCreateDocument(name->c_str());
    }
    return false;
}

void ParameterManager::SaveDocument() const
{
    std::optional<std::string> name;
    {
        ParameterLock lock;
        name = fileName;
    }
    if (name) {
        SaveDocument(name->c_str());
    }
}


void ParameterManager::CreateDocument()
{
    ParameterLock lock;
    auto document = std::make_unique<XMLElement>();
    document->tag = PARAMETERS_TAG;
    auto root = std::make_unique<XMLElement>();
    root->tag = PARAM_GROUP_TAG;
    root->attrs["Name"] = "Root";
    document->children.emplace_back(std::move(root));

    RebindGroupNodes(document->children.front().get());
    XMLDocument = std::move(document);
}

bool ParameterManager::CheckDocument() const
{
    std::unique_ptr<XMLElement> snapshot;
    {
        ParameterLock lock;
        snapshot = XMLDocument->clone();
    }
    return CheckDocument(*snapshot);
}

bool ParameterManager::CheckDocument(const Base::XMLElement& document) const
{
    auto res = Base::CheckXMLDocument(document, ParameterSchema);
    if (res.has_value()) {
        std::string errors;
        for (const auto& error : res.value()) {
            if (!errors.empty()) {
                errors += '\n';
            }
            errors += error;
        }
        return false;
    }

    return true;
}

const Base::XMLElement* ParameterManager::GetRootNode() const
{
    if (!XMLDocument) {
        throw Base::RuntimeError("Parameter document has not been created");
    }
    for (const auto& child : XMLDocument->children) {
        const auto name = child->attrs.find("Name");
        if (child->tag == PARAM_GROUP_TAG && name != child->attrs.end() && name->second == "Root") {
            return child.get();
        }
    }
    throw Base::RuntimeError("Parameter document has no Root group");
}

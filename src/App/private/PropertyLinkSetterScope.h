// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

namespace App {
class DocumentObject;
class Property;

namespace Internal {

// Document mutation callbacks run on the owning lane. Track nested setters on
// that lane so a callback cannot destroy storage still used by a setter.
class PropertyLinkSetterScope
{
public:
    PropertyLinkSetterScope(const DocumentObject* owner, const Property* property) noexcept
        : owner(owner), property(property), previous(active)
    {
        active = this;
    }
    ~PropertyLinkSetterScope() { active = previous; }
    PropertyLinkSetterScope(const PropertyLinkSetterScope&) = delete;
    PropertyLinkSetterScope& operator=(const PropertyLinkSetterScope&) = delete;

    static bool owns(const DocumentObject* object) noexcept
    {
        for (auto* scope = active; scope; scope = scope->previous) {
            if (scope->owner == object) {
                return true;
            }
        }
        return false;
    }
    static bool contains(const Property* prop) noexcept
    {
        for (auto* scope = active; scope; scope = scope->previous) {
            if (scope->property == prop) {
                return true;
            }
        }
        return false;
    }
private:
    const DocumentObject* owner;
    const Property* property;
    PropertyLinkSetterScope* previous;
    inline static thread_local PropertyLinkSetterScope* active = nullptr;
};
}  // namespace Internal
}  // namespace App

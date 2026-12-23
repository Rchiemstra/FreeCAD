// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <FCGlobal.h>

namespace App
{
class Property;

// Guards a property notification or removal on the current thread.
class AppExport PropertyCleaner
{
public:
    explicit PropertyCleaner(Property* property);
    ~PropertyCleaner();
    PropertyCleaner(const PropertyCleaner&) = delete;
    PropertyCleaner& operator=(const PropertyCleaner&) = delete;

    static void add(Property* property);

private:
    Property* prop;
};
}  // namespace App

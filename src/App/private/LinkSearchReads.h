// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <memory>
#include <set>
#include <unordered_map>

#include <App/Document.h>

#include "RecomputeBacklinkTarget.h"

namespace App
{

// Keep the attachment observed during candidate discovery and retain admitted
// objects until the search or its result visitor is finished.
class Document::LinkSearchReads
{
public:
    void capture(const DocumentObject* object, const Internal::RecomputeObjectAttachment& attachment);
    bool admit(const DocumentObject* object);
    void retainResults(const DocumentObject* queried, const std::set<DocumentObject*>& results);

private:
    std::unordered_map<const DocumentObject*, Internal::RecomputeObjectAttachment> captured;
    std::unordered_map<const DocumentObject*, std::unique_ptr<XLinkObjectRead>> admitted;
};

}  // namespace App

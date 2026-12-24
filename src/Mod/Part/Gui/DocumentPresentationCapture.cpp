// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentPresentationCapture.h"

#include <Gui/PresentationCaptureRegistry.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentWouldBlock.h>
#include <Base/Parameter.h>
#include <Base/Tools.h>
#include <Mod/Part/App/PartFeature.h>
#include <Mod/Part/App/Tools.h>

#include "ShapeGeometry.h"

#include <BRepBuilderAPI_Copy.hxx>

#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace PartGui
{
namespace
{

void appendVectors(const std::vector<ShapeGeometry::Vector>& source, std::vector<float>& target)
{
    target.reserve(source.size() * 3U);
    for (const auto& value : source) {
        target.insert(target.end(), value.begin(), value.end());
    }
}

void appendIndices(const std::vector<std::int32_t>& source, std::vector<std::uint32_t>& target)
{
    target.reserve(source.size());
    for (const auto value : source) {
        // Face delimiters are omitted from the packet's packed triangles.
        if (value >= 0) {
            target.push_back(static_cast<std::uint32_t>(value));
        }
    }
}

// The mutex protects only cache metadata. Concurrent misses may mesh twice;
// private OCC copies keep their mutable triangulations independent.
struct CaptureCache
{
    using Key = std::pair<App::DocumentInstanceId, std::string>;
    struct Tessellation
    {
        double deviation;
        double angularDeflection;
        bool normalsFromUV;
    };
    struct Entry;
    using Entries = std::list<std::shared_ptr<Entry>>;
    struct Entry
    {
        Key key;
        TopoDS_Shape shape;
        double deviation;
        double angularDeflection;
        bool normalsFromUV;
        std::shared_ptr<const Gui::PresentationRenderBuffer> buffer;
        std::vector<int> lineToEdge;
        std::size_t bytes {0};
        std::uint64_t generation {0};
        Entries::iterator position;

        bool matches(const TopoDS_Shape& other, double linear, double angle, bool uv) const
        {
            return shape.IsEqual(other) && deviation == linear && angularDeflection == angle
                && normalsFromUV == uv;
        }
    };

    CaptureCache()
        : deleteConnection(App::GetApplication().signalDeleteDocument.connect(
              [this](const App::Document& document) { invalidate(document, true); }))
        , objectDeleteConnection(App::GetApplication().signalDeletedObject.connect(
              [this](const App::DocumentObject& object) { invalidate(object, true); }))
        , shapeChangeConnection(App::GetApplication().signalChangedObject.connect(
              [this](const App::DocumentObject& object, const App::Property& property) {
                  if (dynamic_cast<const Part::PropertyPartShape*>(&property)) {
                      invalidate(object);
                  }
              }))
    {}

    void invalidate(const App::Document& document, bool closing = false)
    {
        const auto instance = document.collaborationIdentity().instanceId;
        std::lock_guard lock(mutex);
        if (closing) {
            std::erase_if(settings, [instance](const auto& item) { return item.first.first == instance; });
        }
        for (auto it = index.begin(); it != index.end();) {
            const auto entry = (it++)->second;
            if (entry->key.first == instance) {
                erase(entry);
            }
        }
    }

    void invalidate(const App::DocumentObject& object, bool deleted = false)
    {
        const auto* document = object.getDocument();
        if (!document) {
            return;
        }
        if (deleted) {
            const auto instance = document->collaborationIdentity().instanceId;
            std::lock_guard lock(mutex);
            settings.erase({instance, object.getID()});
        }
        if (!document->containsObject(&object)) {
            // Deferred deletion replay runs after the stable object identity
            // has been removed. Conservatively invalidate the document then.
            invalidate(*document);
            return;
        }
        const Key key {document->collaborationIdentity().instanceId,
                       document->collaborationObjectIdentity(object)};
        std::lock_guard lock(mutex);
        if (const auto found = index.find(key); found != index.end()) {
            // Also cancels publication by captures holding this generation.
            const auto entry = found->second;
            erase(entry);
        }
    }

    void erase(const std::shared_ptr<Entry>& entry)
    {
        ++entry->generation;
        if (entry->buffer) {
            bytes -= entry->bytes;
            entries.erase(entry->position);
        }
        index.erase(entry->key);
    }

    std::mutex mutex;
    // View settings survive shape invalidation. The numeric object ID is
    // still available when a deferred deletion loses its collaboration ID.
    std::map<std::pair<App::DocumentInstanceId, long>, Tessellation> settings;
    Entries entries;  // Published entries, most recently used first.
    std::map<Key, std::shared_ptr<Entry>> index;  // Includes in-flight misses.
    std::size_t bytes {0};
    std::uint64_t tessellations {0};
#if defined(FREECAD_TEST_PART_CAPTURE_CACHE)
    PresentationCaptureMeshHook meshHook;
#endif
    fastsignals::scoped_connection deleteConnection;
    fastsignals::scoped_connection objectDeleteConnection;
    fastsignals::scoped_connection shapeChangeConnection;
};

CaptureCache& captureCache()
{
    // Lazy initialization ensures the App application exists before connecting.
    static CaptureCache cache;
    return cache;
}

bool capturePartFeaturePresentationRenderBuffer(const App::DocumentObject& object,
                                                const std::string& stableObjectIdentity,
                                                Gui::PresentationRenderBuffer& buffer)
{
    const auto* feature = dynamic_cast<const Part::Feature*>(&object);
    if (!feature || !object.getDocument() || App::DocumentWouldBlock::isGuiThread()) {
        return false;
    }
    const auto& document = *object.getDocument();
    const auto instance = document.collaborationIdentity().instanceId;
    std::optional<CaptureCache::Tessellation> live;
    {
        auto& cache = captureCache();
        std::lock_guard lock(cache.mutex);
        if (auto it = cache.settings.find({instance, object.getID()}); it != cache.settings.end()) {
            live = it->second;
        }
    }
    if (live) {
        return capturePartPresentationRenderBuffer(
            document, stableObjectIdentity, feature->Shape.getValue(), live->deviation,
            live->angularDeflection, live->normalsFromUV, buffer);
    }
    // Before the first live display use the Part workbench defaults.
    const auto settings = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Mod/Part");
    return capturePartPresentationRenderBuffer(
        document, stableObjectIdentity, feature->Shape.getValue(),
        settings->GetFloat("MeshDeviation", 0.2),
        settings->GetFloat("MeshAngularDeflection", 28.65),
        settings->GetBool("NormalsFromUVNodes", true), buffer);
}

const Gui::DocumentPresentationCaptureRegistrar partPresentationCaptureRegistrar {
    "Part::Feature",
    capturePartFeaturePresentationRenderBuffer,
};

TopoDS_Shape presentationShape(const App::DocumentObject& object, const TopoDS_Shape& renderedShape)
{
    TopoDS_Shape shape = renderedShape;
    if (const auto* feature = dynamic_cast<const Part::Feature*>(&object)) {
        const auto& stored = feature->Shape.getValue();
        if (!stored.IsEqual(shape) && stored.IsPartner(shape)
            && stored.Orientation() == shape.Orientation()) {
            // getRenderedShape reapplies Placement through a fresh TopLoc datum
            // even when the matrix is unchanged. Use the persistent location
            // only when topology, orientation and every transform value agree
            // exactly. Cache validity then still uses IsEqual on the stored
            // shape, including its original Location (never just IsPartner).
            const auto& storedTransform = stored.Location().Transformation();
            const auto& renderedTransform = shape.Location().Transformation();
            bool sameTransform = true;
            for (int row = 1; row <= 3; ++row) {
                for (int column = 1; column <= 4; ++column) {
                    sameTransform &= storedTransform.Value(row, column)
                        == renderedTransform.Value(row, column);
                }
            }
            if (sameTransform) {
                shape.Location(stored.Location());
            }
        }
    }
    return shape;
}

}  // namespace

bool cachedPresentationGeometry(const App::DocumentObject& object,
                                const TopoDS_Shape& renderedShape,
                                double deviation, double angularDeflection, bool normalsFromUV,
                                ShapeGeometry& geometry)
{
    const auto* doc = object.getDocument();
    if (!doc || !doc->containsObject(&object) || renderedShape.IsNull()) {
        return false;
    }
    const auto shape = presentationShape(object, renderedShape);
    const CaptureCache::Key key {doc->collaborationIdentity().instanceId,
                                 doc->collaborationObjectIdentity(object)};
    auto& cache = captureCache();
    std::shared_ptr<const CaptureCache::Entry> entry;
    {
        std::lock_guard lock(cache.mutex);
        auto it = cache.index.find(key);
        if (it == cache.index.end() || !it->second->buffer
            || !it->second->matches(shape, deviation, angularDeflection, normalsFromUV)) {
            return false;
        }
        entry = it->second;
        cache.entries.splice(cache.entries.begin(), cache.entries, entry->position);
    }

    // Only the private, successfully packed meshes above can reach this path.
    // Rebuild Coin's triangle delimiters and restore the exact picking map.
    const auto& buffer = *entry->buffer;
    const auto unpack = [](const auto& source, auto& target) {
        target.resize(source.size() / 3);
        for (std::size_t i = 0; i < target.size(); ++i) {
            target[i] = {source[3 * i], source[3 * i + 1], source[3 * i + 2]};
        }
    };
    unpack(buffer.vertices, geometry.vertices);
    unpack(buffer.normals, geometry.normals);
    geometry.faceIndices.resize(buffer.indices.size() / 3 * 4);
    for (std::size_t i = 0, j = 0; i < buffer.indices.size(); i += 3, j += 4) {
        geometry.faceIndices[j] = buffer.indices[i];
        geometry.faceIndices[j + 1] = buffer.indices[i + 1];
        geometry.faceIndices[j + 2] = buffer.indices[i + 2];
        geometry.faceIndices[j + 3] = -1;
    }
    geometry.faceParts.assign(buffer.topology.begin(), buffer.topology.end());
    geometry.edgeIndices = buffer.edgeIndices;
    geometry.pointStartIndex = buffer.pointStartIndex;
    geometry.lineToEdge = entry->lineToEdge;
    return true;
}

void setPresentationTessellation(const App::DocumentObject& object,
                                 double deviation, double angularDeflection, bool normalsFromUV)
{
    const auto* document = object.getDocument();
    if (!document) {
        return;
    }
    auto& cache = captureCache();
    std::lock_guard lock(cache.mutex);
    const auto identity = App::GetApplication().collaborationRegistry().identity(*document);
    if (identity && identity->state == App::DocumentLifecycleState::Live) {
        cache.settings[{identity->instanceId, object.getID()}] = {
            deviation, angularDeflection, normalsFromUV};
    }
}

bool capturePartPresentationRenderBuffer(const App::DocumentObject& object,
                                        const std::string& stableObjectIdentity,
                                        const TopoDS_Shape& renderedShape,
                                        double deviation,
                                        double angularDeflection,
                                        bool normalsFromUV,
                                        Gui::PresentationRenderBuffer& buffer)
{
    if (!object.getDocument() || App::DocumentWouldBlock::isGuiThread()) {
        buffer = Gui::PresentationRenderBuffer {};
        return false;
    }
    const auto shape = presentationShape(object, renderedShape);
    return capturePartPresentationRenderBuffer(
        *object.getDocument(), stableObjectIdentity, shape,
        deviation, angularDeflection, normalsFromUV, buffer);
}

bool capturePartPresentationRenderBuffer(const App::Document& document,
                                        const std::string& stableObjectIdentity,
                                        const TopoDS_Shape& shape,
                                        double deviation,
                                        double angularDeflection,
                                        bool normalsFromUV,
                                        Gui::PresentationRenderBuffer& buffer)
{
    buffer = Gui::PresentationRenderBuffer {};
    buffer.stableObjectIdentity = stableObjectIdentity;
    if (App::DocumentWouldBlock::isGuiThread()) {
        return false;
    }

    auto& cache = captureCache();
    const auto documentIdentity = document.collaborationIdentity();
    const CaptureCache::Key key {documentIdentity.instanceId, stableObjectIdentity};
    std::shared_ptr<CaptureCache::Entry> entry;
    std::shared_ptr<const Gui::PresentationRenderBuffer> hit;
    std::uint64_t generation;
#if defined(FREECAD_TEST_PART_CAPTURE_CACHE)
    PresentationCaptureMeshHook meshHook;
#endif
    {
        std::lock_guard lock(cache.mutex);
        const auto identity = App::GetApplication().collaborationRegistry().identity(key.first);
        if (!identity || identity->state != App::DocumentLifecycleState::Live) {
            return false;
        }
        const auto found = cache.index.find(key);
        if (found != cache.index.end()) {
            entry = found->second;
            // IsEqual includes Location and Orientation. Shape property changes
            // separately invalidate even when TShape identity stays unchanged.
            if (entry->matches(shape, deviation, angularDeflection, normalsFromUV)) {
                hit = entry->buffer;
                if (hit) {
                    cache.entries.splice(cache.entries.begin(), cache.entries, entry->position);
                }
            }
            else {
                cache.erase(entry);
                entry.reset();
            }
        }
        if (!entry) {
            entry = std::make_shared<CaptureCache::Entry>();
            entry->key = key;
            entry->shape = shape;
            entry->deviation = deviation;
            entry->angularDeflection = angularDeflection;
            entry->normalsFromUV = normalsFromUV;
            cache.index.emplace(key, entry);
        }
        generation = entry->generation;
#if defined(FREECAD_TEST_PART_CAPTURE_CACHE)
        meshHook = cache.meshHook;
#endif
    }
    if (hit) {
        buffer = *hit;
        return true;
    }
    Base::ScopeGuard discardUnpublished([&] {
        std::lock_guard lock(cache.mutex);
        if (entry->generation == generation && !entry->buffer) {
            cache.erase(entry);
        }
    });
    if (Part::Tools::isShapeEmpty(shape)) {
        return !stableObjectIdentity.empty();
    }

    // Tessellation cleans and remeshes OCC triangulations. Copy outside
    // the cache lock so shared TShapes and different documents can mesh safely.
    const auto meshShape = BRepBuilderAPI_Copy(shape).Shape();
#if defined(FREECAD_TEST_PART_CAPTURE_CACHE)
    if (meshHook) {
        meshHook(stableObjectIdentity);
    }
#endif
    ShapeGeometry geometry;
    {
        std::lock_guard lock(cache.mutex);
        ++cache.tessellations;
    }
    if (!tessellateShape(meshShape, geometry, deviation, angularDeflection, normalsFromUV)) {
        return false;
    }

    appendVectors(geometry.vertices, buffer.vertices);
    appendVectors(geometry.normals, buffer.normals);
    appendIndices(geometry.faceIndices, buffer.indices);
    appendIndices(geometry.faceParts, buffer.topology);
    buffer.edgeIndices = std::move(geometry.edgeIndices);
    buffer.pointStartIndex = geometry.pointStartIndex;

    // Cache only successfully tessellated, nonempty geometry.
    if (!buffer.vertices.empty() && !stableObjectIdentity.empty()) {
        auto packed = std::make_shared<const Gui::PresentationRenderBuffer>(buffer);
        const std::size_t bytes = packed->vertices.capacity() * sizeof(float)
            + packed->normals.capacity() * sizeof(float)
            + packed->indices.capacity() * sizeof(std::uint32_t)
            + packed->topology.capacity() * sizeof(std::uint32_t)
            + packed->edgeIndices.capacity() * sizeof(std::int32_t)
            + geometry.lineToEdge.capacity() * sizeof(int)
            + packed->stableObjectIdentity.capacity();
        std::lock_guard lock(cache.mutex);
        // Do not dereference the document here: it may have closed mid-mesh.
        const auto identity = App::GetApplication().collaborationRegistry().identity(key.first);
        if (identity && identity->state == App::DocumentLifecycleState::Live
            && entry->generation == generation && !entry->buffer
            && bytes <= PresentationCaptureCacheMaxBytes) {
            while (!cache.entries.empty()
                   && (cache.entries.size() >= PresentationCaptureCacheMaxEntries
                       || cache.bytes + bytes > PresentationCaptureCacheMaxBytes)) {
                const auto oldest = cache.entries.back();
                cache.erase(oldest);
            }
            cache.entries.push_front(entry);
            entry->position = cache.entries.begin();
            entry->bytes = bytes;
            entry->buffer = std::move(packed);
            entry->lineToEdge = std::move(geometry.lineToEdge);
            cache.bytes += bytes;
        }
    }
    return !buffer.vertices.empty() || !stableObjectIdentity.empty();
}

#if defined(FREECAD_TEST_PART_CAPTURE_CACHE)
void setPresentationCaptureMeshHook(PresentationCaptureMeshHook hook)
{
    auto& cache = captureCache();
    std::lock_guard lock(cache.mutex);
    cache.meshHook = std::move(hook);
}
#endif

PresentationCaptureCacheStatistics presentationCaptureCacheStatistics()
{
    auto& cache = captureCache();
    std::lock_guard lock(cache.mutex);
    return {cache.entries.size(), cache.bytes, cache.tessellations};
}

}  // namespace PartGui

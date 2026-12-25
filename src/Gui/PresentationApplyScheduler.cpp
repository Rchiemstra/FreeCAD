// SPDX-License-Identifier: LGPL-2.1-or-later

#include "PresentationApplyScheduler.h"

#include <Inventor/nodes/SoCoordinate3.h>
#include <Inventor/nodes/SoDrawStyle.h>
#include <Inventor/nodes/SoIndexedFaceSet.h>
#include <Inventor/nodes/SoIndexedLineSet.h>
#include <Inventor/nodes/SoMaterial.h>
#include <Inventor/nodes/SoMaterialBinding.h>
#include <Inventor/nodes/SoNormal.h>
#include <Inventor/nodes/SoNormalBinding.h>
#include <Inventor/nodes/SoPointSet.h>
#include <Inventor/nodes/SoPolygonOffset.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoTransform.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

namespace Gui
{

namespace
{

using Clock = std::chrono::steady_clock;

std::uint64_t elapsedMicros(const Clock::time_point start, const Clock::time_point end)
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

// The staging separator takes ownership before we start filling a node's fields.
template<typename Node>
Node* appendNode(SoSeparator* parent)
{
    auto* node = new Node;
    parent->addChild(node);
    return node;
}

SoSeparator* addDetail(SoSeparator* root, const std::array<float, 3>& color,
                       float width, SoDrawStyle::Style style)
{
    auto* detail = appendNode<SoSeparator>(root);
    auto* binding = appendNode<SoMaterialBinding>(detail);
    binding->value = SoMaterialBinding::OVERALL;
    auto* material = appendNode<SoMaterial>(detail);
    material->diffuseColor.setValue(color.data());
    auto* draw = appendNode<SoDrawStyle>(detail);
    draw->style = style;
    if (style == SoDrawStyle::LINES) {
        draw->lineWidth = width;
    }
    else {
        draw->pointSize = width;
    }
    return detail;
}

void addFaces(SoSeparator* root, const PresentationRenderBuffer& buffer)
{
    if (buffer.drawMode == PresentationDrawMode::FlatLines) {
        appendNode<SoPolygonOffset>(root);
    }
    if (!buffer.normals.empty()) {
        auto* binding = appendNode<SoNormalBinding>(root);
        binding->value = SoNormalBinding::PER_VERTEX_INDEXED;
        auto* normals = appendNode<SoNormal>(root);
        const int normalCount = static_cast<int>(buffer.normals.size() / 3);
        normals->vector.setNum(normalCount);
        SbVec3f* vectors = normals->vector.startEditing();
        for (int i = 0; i < normalCount; ++i) {
            vectors[i].setValue(
                buffer.normals[static_cast<std::size_t>(i) * 3U],
                buffer.normals[static_cast<std::size_t>(i) * 3U + 1U],
                buffer.normals[static_cast<std::size_t>(i) * 3U + 2U]);
        }
        normals->vector.finishEditing();
    }

    auto* faces = appendNode<SoIndexedFaceSet>(root);
    const int indexCount = static_cast<int>(buffer.indices.size());
    // Coin face sets expect -1 sentinels between triangles when using
    // indexed triangles; append one sentinel after every three indices.
    const int coinIndexCount = indexCount + (indexCount / 3);
    faces->coordIndex.setNum(coinIndexCount);
    int32_t* indices = faces->coordIndex.startEditing();
    int out = 0;
    for (int i = 0; i < indexCount; ++i) {
        indices[out++] = static_cast<int32_t>(buffer.indices[static_cast<std::size_t>(i)]);
        if ((i % 3) == 2) {
            indices[out++] = -1;
        }
    }
    faces->coordIndex.finishEditing();
}

SoSeparator* buildCoinSubtree(const PresentationRenderBuffer& buffer)
{
    const auto maxCount = static_cast<std::size_t>(std::numeric_limits<int>::max());
    if (buffer.vertices.size() % 3 != 0 || buffer.normals.size() % 3 != 0
        || buffer.indices.size() % 3 != 0 || buffer.vertices.size() / 3 > maxCount
        || buffer.normals.size() / 3 > maxCount || buffer.indices.size() / 3 > maxCount / 4
        || buffer.edgeIndices.size() > maxCount
        || std::any_of(buffer.edgeIndices.begin(), buffer.edgeIndices.end(), [&](std::int32_t i) {
               return i != -1 && static_cast<std::size_t>(i) >= buffer.vertices.size() / 3;
           })
        || std::any_of(buffer.indices.begin(), buffer.indices.end(), [&](std::uint32_t index) {
               return index >= buffer.vertices.size() / 3
                   || (!buffer.normals.empty() && index >= buffer.normals.size() / 3);
           })) {
        return nullptr;
    }
    if (!buffer.topology.empty()) {
        std::size_t triangles = 0;
        for (const auto count : buffer.topology) {
            if (count > buffer.indices.size() / 3 - triangles) {
                return nullptr;
            }
            triangles += count;
        }
        if (triangles != buffer.indices.size() / 3) {
            return nullptr;
        }
    }

    auto* root = new SoSeparator;
    root->ref();

    if (!buffer.placement.isIdentity()) {
        auto* transform = appendNode<SoTransform>(root);
        const auto& position = buffer.placement.getPosition();
        const double* q = buffer.placement.getRotation().getValue();
        transform->translation.setValue(position.x, position.y, position.z);
        transform->rotation.setValue(q[0], q[1], q[2], q[3]);
    }

    const auto& appearance = buffer.material;
    if (appearance.diffuseColor.size() % 3 == 0
        && appearance.diffuseColor.size() / 3 <= maxCount
        && appearance.transparency.size() <= maxCount) {
        auto* material = appendNode<SoMaterial>(root);
        if (appearance.ambientColor.size() == 3) {
            material->ambientColor.setValue(appearance.ambientColor.data());
        }
        if (appearance.specularColor.size() == 3) {
            material->specularColor.setValue(appearance.specularColor.data());
        }
        if (appearance.emissiveColor.size() == 3) {
            material->emissiveColor.setValue(appearance.emissiveColor.data());
        }
        if (!appearance.shininess.empty()) {
            material->shininess.setValue(appearance.shininess.front());
        }
        for (std::size_t i = 0; i < appearance.diffuseColor.size() / 3; ++i) {
            material->diffuseColor.set1Value(static_cast<int>(i),
                appearance.diffuseColor[i * 3], appearance.diffuseColor[i * 3 + 1],
                appearance.diffuseColor[i * 3 + 2]);
        }
        if (!appearance.transparency.empty()) {
            material->transparency.setValues(0, static_cast<int>(appearance.transparency.size()),
                                             appearance.transparency.data());
        }
        auto* binding = appendNode<SoMaterialBinding>(root);
        binding->value = appearance.binding == PresentationMaterialBinding::PerFace
            ? SoMaterialBinding::PER_FACE
            : appearance.binding == PresentationMaterialBinding::PerVertex
                ? SoMaterialBinding::PER_VERTEX_INDEXED : SoMaterialBinding::OVERALL;
    }

    if (!buffer.vertices.empty()) {
        auto* coords = appendNode<SoCoordinate3>(root);
        const int pointCount = static_cast<int>(buffer.vertices.size() / 3);
        coords->point.setNum(pointCount);
        SbVec3f* points = coords->point.startEditing();
        for (int i = 0; i < pointCount; ++i) {
            points[i].setValue(
                buffer.vertices[static_cast<std::size_t>(i) * 3U],
                buffer.vertices[static_cast<std::size_t>(i) * 3U + 1U],
                buffer.vertices[static_cast<std::size_t>(i) * 3U + 2U]);
        }
        coords->point.finishEditing();
    }

    const bool drawFaces = buffer.drawMode == PresentationDrawMode::Shaded
        || buffer.drawMode == PresentationDrawMode::FlatLines;
    if (buffer.drawMode != PresentationDrawMode::Shaded && buffer.pointStartIndex >= 0
        && static_cast<std::size_t>(buffer.pointStartIndex) < buffer.vertices.size() / 3) {
        auto* detail = addDetail(root, buffer.pointColor, buffer.pointSize, SoDrawStyle::POINTS);
        appendNode<SoPointSet>(detail)->startIndex = buffer.pointStartIndex;
    }
    if (drawFaces && !buffer.indices.empty()) {
        // Free edges can reference coordinates outside the face normals array.
        // Keep normal binding and polygon offset local to the faces.
        addFaces(appendNode<SoSeparator>(root), buffer);
    }

    if ((buffer.drawMode == PresentationDrawMode::FlatLines
         || buffer.drawMode == PresentationDrawMode::Wireframe) && !buffer.edgeIndices.empty()) {
        auto* detail = addDetail(root, buffer.lineColor, buffer.lineWidth, SoDrawStyle::LINES);
        auto* lines = appendNode<SoIndexedLineSet>(detail);
        lines->coordIndex.setValues(0, static_cast<int>(buffer.edgeIndices.size()),
                                    buffer.edgeIndices.data());
    }

    return root;
}

}  // namespace

PresentationApplyScheduler::PresentationApplyScheduler(DocumentPresentationCache& cache)
    : _cache(cache)
{}

PresentationApplyScheduler::~PresentationApplyScheduler()
{
    if (_stagingCoinRoot) {
        _stagingCoinRoot->unref();
        _stagingCoinRoot = nullptr;
    }
}

void PresentationApplyScheduler::enqueue(PresentationDelta&& delta)
{
    if (!delta.revision.valid()) {
        return;
    }

    std::lock_guard<std::mutex> lock(_mutex);

    if (!_cache.acceptsPacket(delta.revision)) {
        return;
    }

    if (_stagingPacket) {
        if (delta.revision.sequence <= _stagingPacket->revision.sequence) {
            return;
        }
    }

    if (_stagingCoinRoot) {
        _stagingCoinRoot->unref();
        _stagingCoinRoot = nullptr;
    }

    _stagingPacket = std::move(delta);
    _stagingBuild = {};
    _stagingBuild.revision = _stagingPacket->revision;
    _stagingBuild.status = _stagingPacket->status;
    _stagingBuild.status.state = DocumentPresentationState::Pending;
    _nextSlice = 0;
    // Detached staging root: old committed root stays navigable until commit.
    _stagingCoinRoot = new SoSeparator;
    _stagingCoinRoot->ref();
    rebuildSlicePlan();

    DocumentPresentationStatus pending;
    pending.revision = _stagingPacket->revision;
    pending.state = DocumentPresentationState::Pending;
    pending.statusMessage = _stagingPacket->status.statusMessage;
    _cache.publishObservation(pending);
}

PresentationApplyPumpResult PresentationApplyScheduler::pump(const int budgetMs)
{
    PresentationApplyPumpResult result;
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_stagingPacket || _slicePlan.empty()) {
        return result;
    }

    DocumentPresentationStatus applying;
    applying.revision = _stagingPacket->revision;
    applying.state = DocumentPresentationState::Applying;
    applying.statusMessage = _stagingPacket->status.statusMessage;
    _cache.publishObservation(applying);

    const auto pumpStart = Clock::now();
    const auto deadline =
        budgetMs > 0 ? pumpStart + std::chrono::milliseconds(budgetMs) : Clock::time_point::max();

    while (_nextSlice < _slicePlan.size()) {
        const auto sliceStart = Clock::now();
        if (budgetMs > 0 && sliceStart >= deadline) {
            break;
        }

        applySlice(_slicePlan[_nextSlice]);
        const auto sliceEnd = Clock::now();
        result.sliceDurationsMicros.push_back(elapsedMicros(sliceStart, sliceEnd));
        ++result.slicesApplied;
        ++_nextSlice;

        if (budgetMs > 0 && Clock::now() >= deadline) {
            break;
        }
    }

    if (_nextSlice < _slicePlan.size()) {
        return result;
    }

    result.stagingComplete = true;
    _stagingBuild.status.revision = _stagingBuild.revision;
    _stagingBuild.status.state = DocumentPresentationState::Committed;

    SoSeparator* rootToCommit = _stagingCoinRoot;
    _stagingCoinRoot = nullptr;
    const auto commitResult =
        _cache.tryCommitWithCoinRoot(std::move(_stagingBuild), rootToCommit);
    if (rootToCommit) {
        rootToCommit->unref();
    }
    result.committedRevision = commitResult == PresentationCommitResult::Accepted;
    if (!result.committedRevision) {
        // Keep the previous committed presentation and surface the apply error.
        DocumentPresentationStatus observation = _cache.status();
        observation.state = DocumentPresentationState::Error;
        observation.errorMessage = std::string("presentation commit rejected: ")
            + presentationCommitResultName(commitResult);
        _cache.publishObservation(observation);
    }

    _stagingPacket.reset();
    _stagingBuild = {};
    _slicePlan.clear();
    _nextSlice = 0;

    return result;
}

bool PresentationApplyScheduler::hasStagingWork() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _stagingPacket.has_value();
}

std::optional<PresentationRevision> PresentationApplyScheduler::stagingRevision() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_stagingPacket) {
        return std::nullopt;
    }
    return _stagingPacket->revision;
}

void PresentationApplyScheduler::rebuildSlicePlan()
{
    _slicePlan.clear();
    if (!_stagingPacket) {
        return;
    }

    _slicePlan.push_back({ApplySliceKind::Tree});
    _slicePlan.push_back({ApplySliceKind::Properties});
    _slicePlan.push_back({ApplySliceKind::Selection});

    for (std::size_t index = 0; index < _stagingPacket->renderBuffers.size(); ++index) {
        _slicePlan.push_back({ApplySliceKind::RenderBuffer, index});
    }
}

void PresentationApplyScheduler::applySlice(const ApplySlicePlan& slice)
{
    if (!_stagingPacket) {
        return;
    }

    switch (slice.kind) {
        case ApplySliceKind::Tree:
            _stagingBuild.tree = _stagingPacket->tree;
            break;
        case ApplySliceKind::Properties:
            _stagingBuild.properties = _stagingPacket->properties;
            break;
        case ApplySliceKind::Selection:
            _stagingBuild.selectionMappings = _stagingPacket->selectionMappings;
            break;
        case ApplySliceKind::RenderBuffer:
            if (slice.renderBufferIndex < _stagingPacket->renderBuffers.size()) {
                const auto& source = _stagingPacket->renderBuffers[slice.renderBufferIndex];
                touchBuffer(source);
                if (_stagingBuild.renderBuffers.size() <= slice.renderBufferIndex) {
                    _stagingBuild.renderBuffers.resize(slice.renderBufferIndex + 1);
                }
                _stagingBuild.renderBuffers[slice.renderBufferIndex] = source;
                const auto hidden = std::find_if(
                    _stagingPacket->tree.begin(), _stagingPacket->tree.end(),
                    [&](const PresentationTreeNode& node) {
                        return node.stableObjectIdentity == source.stableObjectIdentity
                            && !node.visible;
                    });
                if (_stagingCoinRoot && hidden == _stagingPacket->tree.end()) {
                    SoSeparator* subtree = buildCoinSubtree(source);
                    if (subtree) {
                        _stagingCoinRoot->addChild(subtree);
                        subtree->unref();
                    }
                }
            }
            break;
    }
}

void PresentationApplyScheduler::touchBuffer(const PresentationRenderBuffer& buffer) const
{
    std::uint64_t checksum = 0;
    for (const float value : buffer.vertices) {
        checksum += static_cast<std::uint64_t>(value * 1000.0F);
    }
    for (const float value : buffer.normals) {
        checksum += static_cast<std::uint64_t>(value * 1000.0F);
    }
    for (const std::uint32_t index : buffer.indices) {
        checksum += index;
    }
    (void)checksum;
}

}  // namespace Gui

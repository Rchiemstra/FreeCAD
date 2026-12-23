// SPDX-License-Identifier: LGPL-2.1-or-later

#include "DocumentPresentationCapture.h"

#include "Application.h"
#include "Document.h"
#include "GuiPythonGate.h"
#include "MainWindow.h"
#include "PresentationCaptureRegistry.h"
#include "Tree.h"
#include "ViewProviderPresentationCapability.h"
#include "ViewProviderGeometryObject.h"

#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentPresentationBoundary.h>
#include <App/GeoFeature.h>
#include <App/GeoFeatureGroupExtension.h>
#include <App/PropertyStandard.h>

#include <Inventor/nodes/SoSwitch.h>
#include <QCoreApplication>
#include <QMetaObject>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace Gui;

namespace
{

using ObjectNames = std::unordered_map<std::string, std::string>;

// A geometric group can display its own shape or its children. In particular,
// a PartDesign Body in Through mode and its final feature are both visible in
// the tree, but only the feature belongs in the rendered scene.
void selectDisplayedGeometry(PresentationDelta& delta, Gui::Document& document,
                             const ObjectNames& names)
{
    std::unordered_set<std::string> excluded;
    std::vector<std::size_t> hidden;
    for (const auto& node : delta.tree) {
        if (node.childIndices.empty()) {
            continue;
        }
        const auto name = names.find(node.stableObjectIdentity);
        auto* provider = name == names.end() ? nullptr
            : document.getViewProviderByName(name->second.c_str());
        auto* group = provider ? provider->getDisplayMaskMode("Group") : nullptr;
        const int mode = provider ? provider->getActualMode() : -1;
        const bool through = group && mode >= 0 && mode < provider->getModeSwitch()->getNumChildren()
            && provider->getModeSwitch()->getChild(mode) == group;
        if (through) {
            excluded.insert(node.stableObjectIdentity);
        }
        if (!node.visible || (group && !through)) {
            hidden.insert(hidden.end(), node.childIndices.begin(), node.childIndices.end());
        }
    }

    std::unordered_set<std::size_t> visited;
    while (!hidden.empty()) {
        const auto index = hidden.back();
        hidden.pop_back();
        if (!visited.insert(index).second) {
            continue;
        }
        const auto& node = delta.tree[index];
        excluded.insert(node.stableObjectIdentity);
        hidden.insert(hidden.end(), node.childIndices.begin(), node.childIndices.end());
    }
    std::erase_if(delta.renderBuffers, [&](const auto& buffer) {
        return excluded.contains(buffer.stableObjectIdentity);
    });
}

void copyDrawStyle(const ViewProviderGeometryObject& provider, PresentationRenderBuffer& buffer)
{
    if (buffer.pointStartIndex < 0) {
        return; // Only Part currently supplies edge and vertex topology.
    }
    const auto* modes = provider.getModeSwitch();
    const int mode = modes->whichChild.getValue();
    if (mode < 0 || mode >= modes->getNumChildren()) {
        return;
    }
    const auto* active = modes->getChild(mode);
    if (active == provider.getDisplayMaskMode("Flat Lines")) {
        buffer.drawMode = PresentationDrawMode::FlatLines;
    }
    else if (active == provider.getDisplayMaskMode("Wireframe")) {
        buffer.drawMode = PresentationDrawMode::Wireframe;
    }
    else if (active == provider.getDisplayMaskMode("Point")) {
        buffer.drawMode = PresentationDrawMode::Points;
    }
    else {
        return;
    }
    const auto copyColor = [&](const char* name, auto& target) {
        if (const auto* prop = provider.getPropertyByName<App::PropertyColor>(name)) {
            const auto color = prop->getValue();
            target = {color.r, color.g, color.b};
        }
    };
    copyColor("LineColor", buffer.lineColor);
    copyColor("PointColor", buffer.pointColor);
    if (const auto* prop = provider.getPropertyByName<App::PropertyFloat>("LineWidth")) {
        buffer.lineWidth = prop->getValue();
    }
    if (const auto* prop = provider.getPropertyByName<App::PropertyFloat>("PointSize")) {
        buffer.pointSize = prop->getValue();
    }
}

}  // namespace

bool Gui::captureDocumentObjectPresentationRenderBuffer(
    const App::Document& document,
    const App::DocumentObject& object,
    const std::string& stableObjectIdentity,
    PresentationRenderBuffer& buffer)
{
    (void)document;
    const auto featureAdmission = GuiPythonGate::verifyFeaturePythonExecution(object);
    if (!featureAdmission.executed()) {
        return false;
    }
    return PresentationCaptureRegistry::tryCapture(object, stableObjectIdentity, buffer);
}

PresentationDelta Gui::buildPresentationDeltaOnDocumentThread(const App::Document& document)
{
    const auto identity = document.collaborationIdentity();

    PresentationDelta delta;
    delta.revision.documentInstanceId = identity.instanceId;
    delta.revision.lifecycleEpoch = identity.lifecycleEpoch;
    delta.status.revision = delta.revision;
    delta.status.state = DocumentPresentationState::Applying;
    delta.status.statusMessage =
        "presentation revision captured on document thread at recompute boundary";

    // Sequence is assigned on the GUI thread when the packet is enqueued.
    delta.revision.sequence = 0;
    delta.revision.sourceModelRevision =
        document.collaborationRevisions().current(App::DocumentRevisionKey::documentStructure());
    delta.status.revision = delta.revision;

    const std::vector<App::DocumentObject*> objects = document.getObjects();
    std::unordered_map<const App::DocumentObject*, std::size_t> indices;
    for (const App::DocumentObject* object : objects) {
        if (!object) {
            continue;
        }
        const std::string stableIdentity = document.collaborationObjectIdentity(*object);

        PresentationTreeNode node;
        node.stableObjectIdentity = stableIdentity;
        node.label = object->Label.getValue();
        node.visible = object->Visibility.getValue();
        indices.emplace(object, delta.tree.size());
        delta.tree.push_back(std::move(node));

        const auto captureDisplayProperty =
            [&](const char* propertyName, const std::string& displayValue) {
                if (propertyName == nullptr || displayValue.empty()) {
                    return;
                }
                PresentationPropertyValue propertyValue;
                propertyValue.stableObjectIdentity = stableIdentity;
                propertyValue.propertyName = propertyName;
                propertyValue.displayValue = displayValue;
                delta.properties.push_back(std::move(propertyValue));
            };
        captureDisplayProperty("Label", object->Label.getValue());
        captureDisplayProperty("Label2", object->Label2.getValue());
        captureDisplayProperty(
            "Visibility",
            object->Visibility.getValue() ? std::string("true") : std::string("false"));

        // Visibility-only changes have no owner-thread capture request. A newly
        // shown object stays absent from committed rendering while a lane is busy;
        // the next recompute boundary restores it.
        if (!object->Visibility.getValue() || !PresentationCaptureRegistry::hasCapture(*object)) {
            continue;
        }

        PresentationRenderBuffer buffer;
        if (captureDocumentObjectPresentationRenderBuffer(
                document,
                *object,
                stableIdentity,
                buffer)) {
            // The tessellation cache is local to the shape. Moving a parent
            // changes the placement even when the child mesh is a cache hit.
            buffer.placement = App::GeoFeature::getGlobalPlacement(object);
            delta.renderBuffers.push_back(std::move(buffer));
            continue;
        }

        PresentationPropertyValue captureStatus;
        captureStatus.stableObjectIdentity = stableIdentity;
        captureStatus.propertyName = "PresentationCapture";
        captureStatus.displayValue = viewProviderPresentationClassificationName(
            ViewProviderPresentationClassification::Unsupported);
        captureStatus.statusAnnotation =
            "document-thread presentation capture missing or failed";
        delta.properties.push_back(std::move(captureStatus));
    }

    for (const auto& [object, index] : indices) {
        const auto* group = object->getExtensionByType<App::GeoFeatureGroupExtension>(true);
        if (!group) {
            continue;
        }
        for (const auto* child : group->Group.getValues()) {
            const auto it = indices.find(child);
            if (it != indices.end()) {
                delta.tree[index].childIndices.push_back(it->second);
            }
        }
    }
    return delta;
}

void Gui::installDocumentPresentationBoundaryHook()
{
    App::setDocumentPresentationBoundaryCallback([](App::Document& appDocument) {
        PresentationDelta delta = buildPresentationDeltaOnDocumentThread(appDocument);
        const std::string documentName = appDocument.getName();
        ObjectNames objectNames;
        for (const auto* object : appDocument.getObjects()) {
            objectNames.emplace(appDocument.collaborationObjectIdentity(*object),
                                object->getNameInDocument());
        }
        if (!QCoreApplication::instance()) {
            return;
        }
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [documentName, objectNames = std::move(objectNames), delta = std::move(delta)]() mutable {
                auto* applicationDocument = App::GetApplication().getDocument(documentName.c_str());
                if (!applicationDocument || !Application::Instance) {
                    return;
                }
                Gui::Document* guiDocument =
                    Application::Instance->getDocument(applicationDocument);
                if (!guiDocument || guiDocument->isAboutToClose()) {
                    return;
                }
                selectDisplayedGeometry(delta, *guiDocument, objectNames);
                // Copy appearance on its owning GUI thread; never read a live
                // ViewProvider from the document-thread geometry capture.
                for (auto& buffer : delta.renderBuffers) {
                    const auto name = objectNames.find(buffer.stableObjectIdentity);
                    auto* provider = name == objectNames.end() ? nullptr
                        : dynamic_cast<ViewProviderGeometryObject*>(
                            guiDocument->getViewProviderByName(name->second.c_str()));
                    if (!provider) {
                        continue;
                    }
                    copyDrawStyle(*provider, buffer);
                    if (provider->ShapeAppearance.getSize() == 0) {
                        continue;
                    }
                    buffer.material = PresentationRenderMaterial {};
                    auto& material = buffer.material;
                    const auto& values = provider->ShapeAppearance.getValues();
                    // Coin uses one set of lighting coefficients even when
                    // diffuse colour and transparency vary by face.
                    const auto& base = values.front();
                    material.ambientColor = {base.ambientColor.r, base.ambientColor.g,
                                             base.ambientColor.b};
                    material.specularColor = {base.specularColor.r, base.specularColor.g,
                                              base.specularColor.b};
                    material.emissiveColor = {base.emissiveColor.r, base.emissiveColor.g,
                                              base.emissiveColor.b};
                    material.shininess = {base.shininess};
                    const bool perFace = values.size() > 1 && values.size() == buffer.topology.size();
                    material.binding = perFace ? PresentationMaterialBinding::PerFace
                                               : PresentationMaterialBinding::Overall;
                    for (std::size_t face = 0; face < (perFace ? values.size() : 1); ++face) {
                        for (std::uint32_t i = 0; i < (perFace ? buffer.topology[face] : 1); ++i) {
                            const auto& value = values[face];
                            material.diffuseColor.insert(material.diffuseColor.end(),
                                {value.diffuseColor.r, value.diffuseColor.g, value.diffuseColor.b});
                            material.transparency.push_back(value.transparency);
                        }
                    }
                }
                auto& cache = guiDocument->presentationCache();
                delta.revision.sequence = cache.committedSequence() + 1;
                if (delta.revision.sourceModelRevision == 0) {
                    delta.revision.sourceModelRevision = delta.revision.sequence;
                }
                delta.status.revision = delta.revision;
                guiDocument->enqueuePresentationDelta(std::move(delta));
                if (auto* window = getMainWindow()) {
                    window->updateActions();
                }
                TreeWidget::updateStatus();
            },
            Qt::QueuedConnection);
    });
}

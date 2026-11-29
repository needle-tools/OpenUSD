#ifndef PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_ADOBE_MATERIAL_H
#define PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_ADOBE_MATERIAL_H

#include "pxr/imaging/hd/material.h"
#include "pxr/usd/usdShade/shader.h"
#include "pxr/usd/usdShade/output.h"
#include <functional>
#include <set>

PXR_NAMESPACE_OPEN_SCOPE

// Adobe import networks have no Sdr implementation in the web runtime. Read
// their authored inputs and the standard USD texture/UV nodes directly.
inline HdMaterialNetworkMap
HdEmscriptenGetAdobeNetwork(UsdShadeShader const& surface, UsdTimeCode time)
{
    HdMaterialNetworkMap result;
    HdMaterialNetwork network;
    std::set<SdfPath> active, completed;
    std::function<bool(UsdShadeShader const&)> visit = [&](UsdShadeShader const& shader) {
        const auto path = shader.GetPath();
        if (completed.count(path)) return true;
        if (!active.insert(path).second) return false;
        HdMaterialNode node;
        node.path = path;
        shader.GetShaderId(&node.identifier);
        const std::string id = node.identifier.GetString();
        if (id != "AdobeStandardMaterial_4_0" && id != "UsdUVTexture" &&
            id != "UsdTransform2d" && id != "UsdPrimvarReader_float2") return false;
        for (const auto& input : shader.GetInputs()) {
            const auto sources = input.GetValueProducingAttributes();
            if (sources.size() > 1) return false;
            const auto source = sources.empty() ? input.GetAttr() : sources.front();
            if (UsdShadeOutput::IsOutput(source)) {
                const UsdShadeShader upstream(source.GetPrim());
                if (!upstream || !visit(upstream)) return false;
                HdMaterialRelationship relationship;
                relationship.inputId = upstream.GetPath();
                relationship.inputName = UsdShadeOutput(source).GetBaseName();
                relationship.outputId = path;
                relationship.outputName = input.GetBaseName();
                network.relationships.push_back(relationship);
            } else {
                VtValue value;
                if (source.Get(&value, time)) node.parameters[input.GetBaseName()] = value;
                const auto space = source.GetColorSpace();
                if (!space.IsEmpty()) node.parameters[TfToken("colorSpace:" + input.GetBaseName().GetString())] = VtValue(space);
            }
        }
        if (id == "UsdPrimvarReader_float2") {
            const auto name = node.parameters.find(TfToken("varname"));
            if (name != node.parameters.end()) {
                if (name->second.IsHolding<TfToken>()) network.primvars.push_back(name->second.UncheckedGet<TfToken>());
                else if (name->second.IsHolding<std::string>()) network.primvars.push_back(TfToken(name->second.UncheckedGet<std::string>()));
            }
        }
        for (const char* name : {"clearcoatModelsTransmissionTint", "normalScale",
                "opacityThreshold", "useSpecularWorkflow", "unlit"}) {
            VtValue value;
            const auto attribute = shader.GetPrim().GetAttribute(TfToken(name));
            if (attribute && attribute.Get(&value, time)) node.parameters[TfToken(name)] = value;
        }
        network.nodes.push_back(std::move(node));
        active.erase(path); completed.insert(path);
        return true;
    };
    if (visit(surface)) {
        result.map[HdMaterialTerminalTokens->surface] = std::move(network);
        result.terminals.push_back(surface.GetPath());
    }
    return result;
}

PXR_NAMESPACE_CLOSE_SCOPE
#endif

#ifndef PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXEC_IMAGING_H
#define PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXEC_IMAGING_H

#include "pxr/exec/execUsd/cacheView.h"
#include "pxr/exec/execUsd/request.h"
#include "pxr/exec/execUsd/system.h"
#include "pxr/exec/execUsd/valueKey.h"
#include "pxr/exec/execIr/xformable.h"
#include "pxr/imaging/hd/light.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/usd/usd/primRange.h"
#include "pxr/usd/usdLux/lightAPI.h"
#include "pxr/usd/usdShade/shader.h"
#include "pxr/usdImaging/usdImaging/primAdapter.h"
#include "pxr/usd/usdGeom/xformCache.h"
#include "pxr/usdImaging/usdImaging/delegate.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <optional>

PXR_NAMESPACE_OPEN_SCOPE

// UsdImagingDelegate takes cumulative transform overrides and propagates their
// dirtiness to its descendants. Keep computed values out of the authored stage.
class WebExecImaging {
public:
    void Update(UsdStageRefPtr const& stage, UsdImagingDelegate& delegate,
                bool rebuild) {
        if (rebuild) _BuildRequest(stage);
        else if (!_request) return;
        UsdImagingDelegate::RigidXformOverridesMap overrides;
        std::map<SdfPath, VtValue> lights;
        if (_request) {
            const UsdTimeCode time = delegate.GetTime();
            _system->ChangeTime(time);
            const auto values = _system->Compute(*_request);
            for (const auto& input : _lightInputs) {
                VtValue value = values.Get(input.second);
                if (!value.IsEmpty()) lights.emplace(input.first, std::move(value));
            }
            UsdGeomXformCache authored(time);
            // Stage traversal visits a driven parent before any driven children.
            for (const auto& driven : _driven) {
                GfMatrix4d local(1);
                if (driven.worldSpace >= 0) {
                    const VtValue space = values.Get(driven.worldSpace);
                    if (space.IsHolding<GfMatrix4d>()) local = space.UncheckedGet<GfMatrix4d>();
                }
                for (auto it = driven.ops.rbegin(); it != driven.ops.rend(); ++it) {
                    auto next = std::next(it);
                    if (next != driven.ops.rend() && it->op.GetAttr() == next->op.GetAttr()
                        && it->op.IsInverseOp() != next->op.IsInverseOp()) {
                        ++it;
                        continue;
                    }
                    VtValue value = it->index >= 0 ? values.Get(it->index) : VtValue();
                    local *= value.IsEmpty() ? it->op.GetOpTransform(time)
                        : UsdGeomXformOp::GetOpTransform(it->op.GetOpType(), value,
                                                        it->op.IsInverseOp());
                }
                if (!driven.reset) {
                    bool reset = false;
                    const auto parent = driven.prim.GetParent();
                    if (driven.ancestor) {
                        local *= authored.ComputeRelativeTransform(parent, driven.ancestor, &reset);
                        if (!reset) local *= overrides.find(driven.ancestor.GetPath())->second;
                    } else {
                        local *= authored.GetLocalToWorldTransform(parent);
                    }
                }
                overrides[driven.prim.GetPath()] = local;
            }
        }
        delegate.SetRigidXformOverrides(overrides);
        std::set<SdfPath> changed;
        for (const auto& item : lights) {
            const auto old = _lights.find(item.first);
            if (old == _lights.end() || old->second != item.second)
                changed.insert(item.first.GetPrimPath());
        }
        for (const auto& old : _lights) {
            if (!lights.count(old.first)) changed.insert(old.first.GetPrimPath());
        }
        _lights.swap(lights);
        for (const auto& path : changed) {
            if (stage->GetPrimAtPath(path))
                delegate.GetRenderIndex().GetChangeTracker().MarkSprimDirty(
                    delegate.ConvertCachePathToIndexPath(path), HdLight::DirtyParams);
        }
    }

    VtValue GetLightInput(UsdStageRefPtr const& stage, SdfPath const& path,
                          TfToken const& param) const {
        if (_lights.empty()) return {};
        const auto prim = stage->GetPrimAtPath(path);
        if (!prim) return {};
        const auto attr = UsdImagingPrimAdapter::LookupLightParamAttribute(prim, param);
        if (!attr) return {};
        const auto found = _lights.find(attr.GetPath());
        return found == _lights.end() ? VtValue() : found->second;
    }

private:
    struct Op { UsdGeomXformOp op; int index; };
    struct Driven {
        UsdPrim prim, ancestor;
        std::vector<Op> ops;
        bool reset;
        int worldSpace;
    };
    std::unique_ptr<ExecUsdSystem> _system;
    std::optional<ExecUsdRequest> _request;
    std::vector<Driven> _driven;

    std::map<SdfPath, int> _lightInputs;
    std::map<SdfPath, VtValue> _lights;

    void _BuildRequest(UsdStageRefPtr const& stage) {
        _request.reset();
        _driven.clear();
        _lightInputs.clear();
        std::set<SdfPath> drivenPaths;
        std::vector<ExecUsdValueKey> keys;
        for (const auto& prim : stage->Traverse()) {
            if (prim.HasAPI<UsdLuxLightAPI>()) {
                for (const auto& prop : prim.GetAuthoredPropertiesInNamespace("inputs")) {
                    const auto attr = prop.As<UsdAttribute>();
                    SdfPathVector sources;
                    if (!attr || !attr.GetConnections(&sources) || sources.empty()) continue;
                    // A shader terminal represents a shading network, not a scalar signal.
                    if (std::any_of(sources.begin(), sources.end(), [&](const SdfPath& p) {
                        return bool(UsdShadeShader(stage->GetPrimAtPath(p.GetPrimPath())));
                    })) continue;
                    _lightInputs.emplace(attr.GetPath(), keys.size());
                    keys.emplace_back(attr);
                }
            }
            const ExecIrXformable rig(prim);
            if (rig) {
                _driven.push_back({prim, {}, {}, true, static_cast<int>(keys.size())});
                keys.emplace_back(rig.GetPosedSpaceAttr());
                drivenPaths.insert(prim.GetPath());
                continue;
            }
            const UsdGeomXformable xf(prim);
            if (!xf || !xf.GetXformOpOrderAttr().HasAuthoredValueOpinion()) continue;
            bool reset = false;
            auto ops = xf.GetOrderedXformOps(&reset);
            if (std::none_of(ops.begin(), ops.end(), [](const UsdGeomXformOp& op) {
                    return op.GetAttr().HasAuthoredConnections();
                })) continue;
            auto ancestor = prim.GetParent();
            while (ancestor && !drivenPaths.count(ancestor.GetPath()))
                ancestor = ancestor.GetParent();
            drivenPaths.insert(prim.GetPath());
            Driven driven{prim, ancestor, {}, reset, -1};
            for (const auto& op : ops) {
                int index = -1;
                if (op.GetAttr().HasAuthoredConnections()) {
                    index = static_cast<int>(keys.size());
                    keys.emplace_back(op.GetAttr());
                }
                driven.ops.push_back({op, index});
            }
            _driven.push_back(std::move(driven));
        }
        if (!keys.empty()) {
            if (!_system) _system = std::make_unique<ExecUsdSystem>(stage);
            _request.emplace(_system->BuildRequest(std::move(keys)));
        } else {
            _system.reset();
        }
    }
};

PXR_NAMESPACE_CLOSE_SCOPE
#endif

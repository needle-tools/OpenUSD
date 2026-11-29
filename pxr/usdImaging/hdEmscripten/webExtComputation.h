#ifndef PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXT_COMPUTATION_H
#define PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXT_COMPUTATION_H

#include "pxr/imaging/hd/extComputation.h"
#include "pxr/imaging/hd/extComputationContextInternal.h"
#include "pxr/imaging/hd/extComputationUtils.h"
#include "pxr/imaging/hd/renderIndex.h"

#include <algorithm>
#include <mutex>

PXR_NAMESPACE_OPEN_SCOPE

// Keep static input aggregators (rest geometry, weights) resident. A mesh
// pulls results from the CPU kernel, which may be shared by several rprims.
class WebExtComputation final : public HdExtComputation {
    using Values = HdExtComputationUtils::ValueStore;
public:
    using HdExtComputation::HdExtComputation;

    void Sync(HdSceneDelegate* delegate, HdRenderParam* param,
              HdDirtyBits* dirtyBits) override {
        const HdDirtyBits bits = *dirtyBits;
        HdExtComputation::Sync(delegate, param, dirtyBits);
        if (bits & (DirtyInputDesc | DirtySceneInput)) {
            Values values;
            for (const auto& name : GetSceneInputNames()) {
                values.emplace(name, delegate->GetExtComputationInput(GetId(), name));
            }
            if (values != _sceneInputs) {
                _sceneInputs = std::move(values);
                _valid = false;
            }
        }
        if (bits & (DirtyInputDesc | DirtyOutputDesc | DirtyKernel |
                    DirtyElementCount | DirtyDispatchCount)) _valid = false;
        *dirtyBits &= ~DirtySceneInput;
    }

    static VtValue Read(HdSceneDelegate* delegate, const SdfPath& id,
                        const TfToken& output) {
        SdfPathVector visiting;
        return _Read(delegate, id, output, visiting);
    }

private:
    static VtValue _Read(HdSceneDelegate* delegate, const SdfPath& id,
                         const TfToken& output, SdfPathVector& visiting) {
        auto* comp = static_cast<WebExtComputation*>(delegate->GetRenderIndex()
            .GetSprim(HdPrimTypeTokens->extComputation, id));
        if (!TF_VERIFY(comp) ||
            !TF_VERIFY(std::find(visiting.begin(), visiting.end(), id) == visiting.end(),
                       "Cyclic computation at <%s>", id.GetText())) return {};
        if (comp->IsInputAggregation()) {
            auto it = comp->_sceneInputs.find(output);
            return it != comp->_sceneInputs.end() ? it->second : VtValue();
        }

        // Resolve dependencies before locking. Hydra syncs sprims before
        // concurrent rprim reads, so scene inputs are immutable here.
        Values inputs;
        visiting.push_back(id);
        for (const auto& source : comp->GetComputationInputs()) {
            inputs.emplace(source.name, _Read(delegate, source.sourceComputationId,
                                              source.sourceComputationOutputName, visiting));
        }
        visiting.pop_back();
        std::lock_guard<std::mutex> lock(comp->_mutex);
        if (!comp->_valid || comp->_boundInputs != inputs) {
            HdExtComputationContextInternal context;
            for (const auto& entry : comp->_sceneInputs) context.SetInputValue(entry.first, entry.second);
            for (const auto& entry : inputs) context.SetInputValue(entry.first, entry.second);
            delegate->InvokeExtComputation(id, &context);
            comp->_outputs.clear();
            if (context.HasComputationError()) {
                TF_WARN("CPU computation failed at <%s>", id.GetText());
                comp->_valid = false;
                return {};
            }
            for (const auto& desc : comp->GetComputationOutputs()) {
                VtValue value;
                if (context.GetOutputValue(desc.name, &value))
                    comp->_outputs.emplace(desc.name, std::move(value));
            }
            comp->_boundInputs = std::move(inputs);
            comp->_valid = true;
        }
        auto it = comp->_outputs.find(output);
        return it != comp->_outputs.end() ? it->second : VtValue();
    }

    Values _sceneInputs, _boundInputs, _outputs;
    std::mutex _mutex;
    bool _valid = false;
};

PXR_NAMESPACE_CLOSE_SCOPE
#endif

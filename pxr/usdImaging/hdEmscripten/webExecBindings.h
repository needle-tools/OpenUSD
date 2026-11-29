#ifndef PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXEC_BINDINGS_H
#define PXR_USD_IMAGING_HD_EMSCRIPTEN_WEB_EXEC_BINDINGS_H

#include "pxr/exec/ef/time.h"
#include "pxr/exec/exec/builtinComputations.h"
#include "pxr/exec/execIr/types.h"
#include "pxr/exec/execUsd/cacheView.h"
#include "pxr/exec/execUsd/request.h"
#include "pxr/exec/execUsd/system.h"
#include "pxr/exec/execUsd/valueOverride.h"

namespace pxr { namespace hdEmscriptenExec {
using namespace PXR_NS;
using emscripten::val;
using hdEmscriptenValues::_TypeError;

struct Context {
    explicit Context(UsdStage& source) : stage(&source), system(stage) {}
    UsdStageRefPtr stage;
    ExecUsdSystem system;
};

inline ExecUsdValueKey ReadKey(UsdStage const& stage, val const& key) {
    const bool shorthand = key.typeOf().as<std::string>() == "string";
    const auto pathValue = shorthand ? key : key["path"];
    if (pathValue.typeOf().as<std::string>() != "string")
        _TypeError("An OpenExec key requires a USD path");
    const SdfPath path(pathValue.as<std::string>());
    if (!path.IsAbsolutePath()) _TypeError("OpenExec paths must be absolute");
    const auto name = shorthand ? val::undefined() : key["computation"];
    const TfToken computation(name.isUndefined() ? std::string() : name.as<std::string>());
    if (path.IsPrimPropertyPath()) {
        if (const auto attr = stage.GetAttributeAtPath(path))
            return computation.IsEmpty() ? ExecUsdValueKey(attr) : ExecUsdValueKey(attr, computation);
    } else if (path.IsAbsoluteRootOrPrimPath()) {
        if (computation.IsEmpty()) _TypeError("A prim key requires a computation name");
        if (const auto prim = stage.GetPrimAtPath(path)) return ExecUsdValueKey(prim, computation);
    }
    _TypeError("No OpenExec provider at " + path.GetString());
}

inline val ResultToJs(VtValue const& value) {
    if (value.IsHolding<EfTime>()) {
        const auto& time = value.UncheckedGet<EfTime>();
        val result = val::object();
        result.set("timeCode", time.GetTimeCode().GetValue());
        result.set("splineFlags", static_cast<unsigned>(time.GetSplineEvaluationFlags()));
        return result;
    }
    if (value.IsHolding<ExecIrResult>()) {
        val result = val::object();
        for (const auto& field : value.UncheckedGet<ExecIrResult>())
            result.set(field.first.GetString(), ResultToJs(field.second));
        return result;
    }
    return hdEmscriptenValues::_VtValueToJsVal(value);
}

class Request {
public:
    Request(std::shared_ptr<Context> context, std::vector<ExecUsdValueKey> keys)
        : _context(std::move(context)), _size(keys.size()),
          _request(_context->system.BuildRequest(std::move(keys))) {}

    bool IsValid() const { return _request.IsValid(); }
    void Prepare() {
        _CheckValid();
        _context->system.PrepareRequest(_request);
    }
    val Compute() {
        _CheckValid();
        return _Extract(_context->system.Compute(_request));
    }
    val ComputeWithOverrides(val const& entries) {
        _CheckValid();
        if (!hdEmscriptenValues::_IsJsArray(entries)) _TypeError("Expected an array of overrides");
        ExecUsdValueOverrideVector overrides;
        for (unsigned i = 0, n = entries["length"].as<unsigned>(); i < n; ++i) {
            const auto entry = entries[i];
            auto key = ReadKey(*_context->stage, entry);
            const auto type = hdEmscriptenGenerated::_FindValueTypeName(entry["type"].as<std::string>());
            if (!type) _TypeError("Unknown USD override type");
            overrides.push_back({std::move(key), hdEmscriptenGenerated::_ValueFromVal(type, entry["value"])});
        }
        return _Extract(_context->system.ComputeWithOverrides(_request, std::move(overrides)));
    }
private:
    void _CheckValid() const {
        if (!IsValid()) _TypeError("OpenExec request expired after a stage change");
    }
    val _Extract(ExecUsdCacheView const& view) const {
        val result = val::array();
        for (unsigned i = 0; i < _size; ++i)
            result.set(i, ResultToJs(view.Get(i)));
        return result;
    }
    std::shared_ptr<Context> _context;
    unsigned _size;
    ExecUsdRequest _request;
};

class System {
public:
    explicit System(UsdStage& stage) : _context(std::make_shared<Context>(stage)) {}
    void ChangeTime(double time) { _context->system.ChangeTime(hdEmscriptenGenerated::_TimeCode(time)); }
    std::shared_ptr<Request> BuildRequest(val const& entries) {
        if (!hdEmscriptenValues::_IsJsArray(entries)) _TypeError("Expected an array of OpenExec keys");
        std::vector<ExecUsdValueKey> keys;
        for (unsigned i = 0, n = entries["length"].as<unsigned>(); i < n; ++i)
            keys.emplace_back(ReadKey(*_context->stage, entries[i]));
        return std::make_shared<Request>(_context, std::move(keys));
    }
private:
    std::shared_ptr<Context> _context;
};
}}
#endif

// Shared Hydra instancer evaluation. Included inside the PXR namespace.
class HdNeedleInstancer final : public HdInstancer {
public:
    HdNeedleInstancer(HdSceneDelegate* delegate, SdfPath const& id)
        : HdInstancer(delegate, id)
        , _visible(true)
    {
    }

    void Sync(HdSceneDelegate *delegate,
              HdRenderParam *renderParam,
              HdDirtyBits *dirtyBits) override
    {
        if (*dirtyBits & HdChangeTracker::DirtyVisibility) {
            _visible = delegate->GetVisible(GetId());
        }

        _UpdateInstancer(delegate, dirtyBits);

        if (HdChangeTracker::IsAnyPrimvarDirty(*dirtyBits, GetId())) {
            _SyncPrimvars(delegate, *dirtyBits);
        }
    }

    struct Primvar {
        size_t dimension;
        std::vector<float> values;
    };
    using Primvars = std::map<TfToken, Primvar>;

    VtMatrix4dArray ComputeInstanceTransforms(SdfPath const &prototypeId,
                                              Primvars* primvars = nullptr)
    {
        if (!_visible) {
            return {};
        }

        HdSceneDelegate *delegate = GetDelegate();
        VtIntArray instanceIndices =
            delegate->GetInstanceIndices(GetId(), prototypeId);
        GfMatrix4d instancerTransform =
            delegate->GetInstancerTransform(GetId());

        VtMatrix4dArray transforms(instanceIndices.size());
        for (size_t i = 0; i < instanceIndices.size(); ++i) {
            transforms[i] = instancerTransform;
        }

        _ApplyTranslations(instanceIndices, &transforms);
        _ApplyRotations(instanceIndices, &transforms);
        _ApplyScales(instanceIndices, &transforms);
        _ApplyTransforms(instanceIndices, &transforms);

        if (primvars) {
            _GatherPrimvars(instanceIndices, primvars);
        }

        if (GetParentId().IsEmpty()) {
            return transforms;
        }

        HdInstancer *parentInstancer =
            delegate->GetRenderIndex().GetInstancer(GetParentId());
        HdNeedleInstancer *parent =
            dynamic_cast<HdNeedleInstancer*>(parentInstancer);
        if (!parent) {
            return transforms;
        }

        Primvars parentPrimvars;
        VtMatrix4dArray parentTransforms =
            parent->ComputeInstanceTransforms(GetId(), primvars ? &parentPrimvars : nullptr);
        if (primvars) {
            // Flatten attributes in the same parent-major order as transforms.
            // A value from the nearest instancer wins over an enclosing one.
            for (auto& entry : *primvars) {
                auto& values = entry.second.values;
                auto child = std::move(values);
                values.clear();
                values.reserve(child.size() * parentTransforms.size());
                for (size_t i = 0; i < parentTransforms.size(); ++i) {
                    values.insert(values.end(), child.begin(), child.end());
                }
            }
            for (const auto& entry : parentPrimvars) {
                const auto& parentValue = entry.second;
                auto result = primvars->emplace(entry.first, Primvar{parentValue.dimension, {}});
                if (!result.second) continue;
                auto& values = result.first->second.values;
                values.reserve(parentValue.values.size() * transforms.size());
                for (size_t i = 0; i < parentTransforms.size(); ++i) {
                    auto first = parentValue.values.begin() + i * parentValue.dimension;
                    for (size_t j = 0; j < transforms.size(); ++j) {
                        values.insert(values.end(), first, first + parentValue.dimension);
                    }
                }
            }
        }
        VtMatrix4dArray final(parentTransforms.size() * transforms.size());
        for (size_t i = 0; i < parentTransforms.size(); ++i) {
            for (size_t j = 0; j < transforms.size(); ++j) {
                final[i * transforms.size() + j] =
                    transforms[j] * parentTransforms[i];
            }
        }
        return final;
    }

private:
    std::map<TfToken, VtValue> _primvarMap;
    bool _visible;

    void _GatherPrimvars(const VtIntArray& indices, Primvars* result) const
    {
        const auto& builtin = GetBuiltinPrimvarNames();
        for (const auto& entry : _primvarMap) {
            if (std::find(builtin.begin(), builtin.end(), entry.first) != builtin.end()) continue;
            const HdVtBufferSource buffer(entry.first, entry.second, 1, false);
            const HdType type = buffer.GetTupleType().type;
            if (type == HdTypeInvalid) continue;
            const HdType component = HdGetComponentType(type);
            const size_t dimension = HdGetComponentCount(type);
            if (dimension > 4 || (component != HdTypeFloat &&
                                  component != HdTypeInt32 && component != HdTypeBool)) continue;

            const size_t count = buffer.GetNumElements();
            const auto* floats = static_cast<const float*>(buffer.GetData());
            const auto* ints = static_cast<const int32_t*>(buffer.GetData());
            Primvar sample{dimension, {}};
            sample.values.reserve(indices.size() * dimension);
            for (int index : indices) {
                if (index < 0 || static_cast<size_t>(index) >= count) break;
                for (size_t c = 0; c < dimension; ++c) {
                    const size_t offset = index * dimension + c;
                    sample.values.push_back(component == HdTypeFloat ? floats[offset] : ints[offset]);
                }
            }
            if (sample.values.size() == indices.size() * dimension) {
                result->emplace(entry.first, std::move(sample));
            }
        }
    }

    void _SyncPrimvars(HdSceneDelegate *delegate, HdDirtyBits dirtyBits)
    {
        SdfPath const& id = GetId();
        HdPrimvarDescriptorVector primvars =
            delegate->GetPrimvarDescriptors(id, HdInterpolationInstance);

        for (auto it = _primvarMap.begin(); it != _primvarMap.end();) {
            const auto present = std::find_if(primvars.begin(), primvars.end(),
                [&](const HdPrimvarDescriptor& desc) { return desc.name == it->first; });
            if (present == primvars.end()) it = _primvarMap.erase(it);
            else ++it;
        }

        for (HdPrimvarDescriptor const& primvar : primvars) {
            if (!HdChangeTracker::IsPrimvarDirty(dirtyBits, id, primvar.name)) {
                continue;
            }

            VtValue value = delegate->Get(id, primvar.name);
            if (value.IsEmpty()) {
                _primvarMap.erase(primvar.name);
            } else {
                _primvarMap[primvar.name] = value;
            }
        }
    }

    template <class ArrayT, class ValueT>
    static bool _SampleArray(
        VtValue const &value,
        int index,
        ValueT *outValue)
    {
        if (!value.IsHolding<ArrayT>() || index < 0) {
            return false;
        }

        ArrayT const &array = value.UncheckedGet<ArrayT>();
        if (static_cast<size_t>(index) >= array.size()) {
            return false;
        }

        *outValue = array[index];
        return true;
    }

    VtValue const *_GetPrimvar(TfToken const &name) const
    {
        auto const it = _primvarMap.find(name);
        return it == _primvarMap.end() ? nullptr : &it->second;
    }

    void _ApplyTranslations(
        VtIntArray const &indices,
        VtMatrix4dArray *transforms) const
    {
        VtValue const *value = _GetPrimvar(HdInstancerTokens->instanceTranslations);
        if (!value) {
            return;
        }

        for (size_t i = 0; i < indices.size(); ++i) {
            GfVec3f translate;
            if (_SampleArray<VtVec3fArray>(*value, indices[i], &translate)) {
                GfMatrix4d matrix(1);
                matrix.SetTranslate(GfVec3d(translate));
                (*transforms)[i] = matrix * (*transforms)[i];
            }
        }
    }

    void _ApplyRotations(
        VtIntArray const &indices,
        VtMatrix4dArray *transforms) const
    {
        VtValue const *value = _GetPrimvar(HdInstancerTokens->instanceRotations);
        if (!value) {
            return;
        }

        for (size_t i = 0; i < indices.size(); ++i) {
            GfVec4f quat;
            if (_SampleArray<VtVec4fArray>(*value, indices[i], &quat)) {
                GfMatrix4d matrix(1);
                matrix.SetRotate(GfQuatd(
                    quat[0], quat[1], quat[2], quat[3]));
                (*transforms)[i] = matrix * (*transforms)[i];
            }
        }
    }

    void _ApplyScales(
        VtIntArray const &indices,
        VtMatrix4dArray *transforms) const
    {
        VtValue const *value = _GetPrimvar(HdInstancerTokens->instanceScales);
        if (!value) {
            return;
        }

        for (size_t i = 0; i < indices.size(); ++i) {
            GfVec3f scale;
            if (_SampleArray<VtVec3fArray>(*value, indices[i], &scale)) {
                GfMatrix4d matrix(1);
                matrix.SetScale(GfVec3d(scale));
                (*transforms)[i] = matrix * (*transforms)[i];
            }
        }
    }

    void _ApplyTransforms(
        VtIntArray const &indices,
        VtMatrix4dArray *transforms) const
    {
        VtValue const *value = _GetPrimvar(HdInstancerTokens->instanceTransforms);
        if (!value) {
            return;
        }

        for (size_t i = 0; i < indices.size(); ++i) {
            GfMatrix4d matrix;
            if (_SampleArray<VtMatrix4dArray>(*value, indices[i], &matrix)) {
                (*transforms)[i] = matrix * (*transforms)[i];
            }
        }
    }
};


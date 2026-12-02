#pragma once

// Dear ImGui widgets for any class registered with cpp-props-nonintrusive,
// chosen and limited by the attribute strings described in vsd/properties.hpp.
//
//     vsd::Material edited = material;
//     if (vsd::ui::editProperties(edited)) renderer.editMaterial(index, edited);
//
// Header-only and not compiled into vsd::render, which has no UI: include it
// from code that already builds Dear ImGui. Works for your own classes too:
// register them with props::registry::class_<T>() and the same keys.

#include "properties.hpp"

#include <imgui.h>

#include <glm/vec3.hpp>

#include <functional>
#include <string>
#include <typeinfo>

namespace vsd::ui {

struct PropertyEditOptions {
    // Grey out fixed=1 properties, with their help as the reason: right when
    // the object is the one a live Renderer was built from.
    bool lockFixed = false;
    // Return a reason to grey out one property, shown as its tooltip, or
    // nullptr to leave it to the rules above.
    std::function<const char*(const props::property&)> disabledReason;
};

namespace detail {

inline const char* numberFormat(const PropertyAttributes& a, const char* fallback) {
    return a.format.empty() ? fallback : a.format.c_str();
}

inline ImGuiSliderFlags sliderFlags(const PropertyAttributes& a) {
    return a.logarithmic ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None;
}

// InputText straight into a std::string, growing it as the user types, so a
// value of any length is edited whole.
inline bool inputString(const char* label, std::string& value) {
    auto resize = [](ImGuiInputTextCallbackData* data) {
        if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
            auto* text = static_cast<std::string*>(data->UserData);
            text->resize(static_cast<size_t>(data->BufTextLen));
            data->Buf = text->data();
        }
        return 0;
    };
    return ImGui::InputText(label, value.data(), value.capacity() + 1,
                            ImGuiInputTextFlags_CallbackResize, resize, &value);
}

// A number widget for any ImGui scalar type: a slider with both limits, else a
// drag clamped to whichever limit there is.
template <class N>
bool editScalar(const char* label, ImGuiDataType type, N& value, const PropertyAttributes& a,
                const char* fallbackFormat, float defaultStep) {
    const N lo = static_cast<N>(a.min), hi = static_cast<N>(a.max);
    if (a.hasMin && a.hasMax) {
        return ImGui::SliderScalar(label, type, &value, &lo, &hi,
                                   numberFormat(a, fallbackFormat), sliderFlags(a));
    }
    const float step = a.hasStep ? static_cast<float>(a.step) : defaultStep;
    return ImGui::DragScalar(label, type, &value, step, a.hasMin ? &lo : nullptr,
                             a.hasMax ? &hi : nullptr, numberFormat(a, fallbackFormat),
                             sliderFlags(a));
}

}  // namespace detail

// One widget for one property of `object`. Returns true when the value was
// changed and the property accepted it. A non-null `disabledReason` greys the
// widget out and becomes its tooltip.
template <class T>
bool editProperty(T& object, const props::property& p, const char* disabledReason = nullptr) {
    const PropertyAttributes a     = propertyAttributes(p);
    const char*              label = a.label.c_str();
    const std::type_info&    type  = p.value_type;
    bool                     changed = false;

    ImGui::PushID(p.name.c_str());
    ImGui::BeginDisabled(disabledReason != nullptr || p.is_read_only());

    if (type == typeid(bool)) {
        bool v = p.template get<T, bool>(&object);
        if (ImGui::Checkbox(label, &v)) changed = p.set(&object, v);
    } else if (type == typeid(float)) {
        float v = p.template get<T, float>(&object);
        if (detail::editScalar(label, ImGuiDataType_Float, v, a, "%.3f", 0.01f)) {
            changed = p.set(&object, v);
        }
    } else if (type == typeid(double)) {
        double v = p.template get<T, double>(&object);
        if (detail::editScalar(label, ImGuiDataType_Double, v, a, "%.3f", 0.01f)) {
            changed = p.set(&object, v);
        }
    } else if (type == typeid(int) || type == typeid(unsigned) || type == typeid(short) ||
               type == typeid(unsigned short) || type == typeid(long) ||
               type == typeid(unsigned long) || type == typeid(long long)) {
        // Read and written through long long; the property refuses a value
        // its own type cannot hold, so an unsigned one never goes negative.
        long long v = p.template get<T, long long>(&object);
        if (detail::editScalar(label, ImGuiDataType_S64, v, a, "%lld", 1.0f)) {
            changed = p.set(&object, v);
        }
    } else if (type == typeid(glm::vec3)) {
        glm::vec3 v = p.template get<T, glm::vec3>(&object);
        bool      edited = false;
        if (a.isColor()) {
            // Linear colour: no sRGB conversion, so what is edited is what
            // reaches the shader.
            edited = ImGui::ColorEdit3(label, &v.x,
                                       ImGuiColorEditFlags_Float |
                                           (a.hdr ? ImGuiColorEditFlags_HDR : 0));
        } else {
            // Each limit only when it is set: ImGui leaves a drag unclamped
            // when min >= max, which would drop a lone min or max.
            const float step = a.hasStep ? static_cast<float>(a.step) : 0.01f;
            const float lo = static_cast<float>(a.min), hi = static_cast<float>(a.max);
            edited = ImGui::DragScalarN(label, ImGuiDataType_Float, &v.x, 3, step,
                                        a.hasMin ? &lo : nullptr, a.hasMax ? &hi : nullptr,
                                        detail::numberFormat(a, "%.3f"));
        }
        if (edited) changed = p.set(&object, v);
    } else if (type == typeid(std::string)) {
        std::string v = p.template get<T, std::string>(&object);
        if (detail::inputString(label, v)) changed = p.set(&object, v);
    } else {
        // No widget for this type: show its text form, if it has one.
        ImGui::LabelText(label, "%s", p.template get<T, std::string>(&object).c_str());
    }

    ImGui::EndDisabled();
    const char* tooltip = disabledReason ? disabledReason : a.help.c_str();
    if (tooltip[0] != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", tooltip);
    }
    ImGui::PopID();
    return changed;
}

// A widget for every property of `object`, in their order attribute's order. Returns true
// when any of them changed.
template <class T>
bool editProperties(T& object, const PropertyEditOptions& options = {}) {
    registerProperties();
    bool changed = false;
    ImGui::PushID(&object);
    for (const props::property* property : orderedProperties<T>()) {
        const props::property& p = *property;
        const char* reason = options.disabledReason ? options.disabledReason(p) : nullptr;
        if (!reason && options.lockFixed) {
            const PropertyAttributes a = propertyAttributes(p);
            if (a.fixed) {
                static thread_local std::string fixedReason;
                fixedReason = a.help.empty() ? "Fixed once the renderer is built." : a.help;
                reason      = fixedReason.c_str();
            }
        }
        changed |= editProperty(object, p, reason);
    }
    ImGui::PopID();
    return changed;
}

}  // namespace vsd::ui

#pragma once

// The library's editable types described as properties, with
// cpp-props-nonintrusive (https://github.com/bagobor/cpp-props-nonintrusive),
// so a UI, a console or a settings file can list, read and change them by name
// without code written for each type.
//
//     vsd::registerProperties();               // once; later calls do nothing
//     const props::property& p = props::registry::get<vsd::Material>("roughness");
//     p.set(&material, 0.25f);                 // or p.set(&material, "0.25")
//
//     props::registry::for_each<vsd::Material>([&](const props::property& p) {
//         const vsd::PropertyAttributes a = vsd::propertyAttributes(p);
//         // a.label, a.min, a.max, a.help ... pick a widget
//     });
//
// Registered, under these class names:
//   vsd::Material      colour, metallic, roughness, transparency, frost
//   vsd::LightState    position, colour, intensity
//   vsd::FrameContext  ambient colour and intensity, exposure, animation time
//                      (not the camera matrices)
//   vsd::DofSettings   the lens and bokeh controls
//   vsd::Config        the renderer settings a program would expose; all are
//                      read when a Renderer is built, so they are fixed=1
//
// Each property carries an attribute string, "key=value;key=value", with the
// keys below. vsd/imgui_properties.hpp turns them into Dear ImGui widgets.
//
//   label    what to call it on screen (the property name is the field name)
//   help     a sentence for a tooltip
//   min max  limits; with both, a slider
//   step     drag speed when there are not both limits
//   format   printf format for the number, e.g. "%.2f m"
//   log=1    a logarithmic slider: the value is a multiplier or spans decades
//   editor   "color" for a glm::vec3 that is a linear RGB colour
//   hdr=1    a colour that may exceed 1
//   fixed=1  read when the Renderer is built; changing it afterwards does
//            nothing until a new Renderer is made
//   order    position in a panel; props itself lists properties by name, so
//            registerProperties() numbers them in declaration order
//
// glm::vec3 values are read and written in their own type (get<T, glm::vec3>,
// set(&object, glm::vec3{...})); they have no text form.

#include "config.hpp"
#include "frame_types.hpp"
#include "scene.hpp"

#include <props/props.h>

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace vsd {

// Registers every class above with props::registry. Safe to call more than
// once and from any thread that is not racing another first call.
void registerProperties();

// One property's attribute string, parsed. Keys it does not know are ignored.
struct PropertyAttributes {
    std::string label;   // falls back to the property name
    std::string help;
    std::string format;
    std::string editor;
    double      min = 0.0, max = 0.0, step = 0.0;
    bool        hasMin = false, hasMax = false, hasStep = false;
    bool        logarithmic = false;
    bool        hdr         = false;
    bool        fixed       = false;
    int         order       = std::numeric_limits<int>::max();  // unnumbered last

    bool isColor() const { return editor == "color"; }
};

PropertyAttributes propertyAttributes(const props::property& property);

// T's properties sorted by their order attribute, then by name, for a panel.
template <class T>
std::vector<const props::property*> orderedProperties() {
    std::vector<std::pair<int, const props::property*>> found;
    props::registry::for_each<T>([&](const props::property& p) {
        found.emplace_back(propertyAttributes(p).order, &p);
    });
    // Stable, and for_each visits by name, so unnumbered ones stay in name order.
    std::stable_sort(found.begin(), found.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<const props::property*> out;
    out.reserve(found.size());
    for (const auto& entry : found) out.push_back(entry.second);
    return out;
}

}  // namespace vsd

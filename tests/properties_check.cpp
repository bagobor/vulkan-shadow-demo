// CPU checks for the library's property descriptions (src/vsd/properties.cpp):
// every registered class can be found by name, values read and written by name
// land in the right fields, glm::vec3 colours go through in their own type,
// and the attribute strings parse into what a UI needs. Prints a FAIL line per
// failed check and returns non-zero if any did.
#include "vsd/properties.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

template <class T>
std::vector<std::string> names() {
    std::vector<std::string> out;
    for (const props::property* p : vsd::orderedProperties<T>()) out.push_back(p->name);
    return out;
}

}  // namespace

int main() {
    vsd::registerProperties();
    vsd::registerProperties();  // a second call must not register twice

    for (const char* name : {"vsd::Material", "vsd::LightState", "vsd::FrameContext",
                             "vsd::DofSettings", "vsd::Config"}) {
        check(static_cast<bool>(props::registry::find(name)), std::string(name) + " is registered");
    }
    check(names<vsd::Material>() ==
              std::vector<std::string>{"color", "metallic", "roughness", "transparency", "blur"},
          "Material's properties are listed once each, in declaration order");

    vsd::Material material;
    const props::property& roughness = props::registry::get<vsd::Material>("roughness");
    check(roughness.set(&material, "0.25") && std::abs(material.roughness - 0.25f) < 1e-6f,
          "roughness is written from text");
    check(roughness.set(&material, 0.5f) && material.roughness == 0.5f,
          "roughness is written as a float");
    check(!roughness.set(&material, "rough"), "text that is not a number is refused");

    const props::property& color = props::registry::get<vsd::Material>("color");
    check(color.set(&material, glm::vec3(0.1f, 0.2f, 0.3f)) &&
              material.color == glm::vec3(0.1f, 0.2f, 0.3f),
          "a colour is written as a glm::vec3");
    check(color.get<vsd::Material, glm::vec3>(&material) == glm::vec3(0.1f, 0.2f, 0.3f),
          "a colour is read as a glm::vec3");

    const vsd::PropertyAttributes rough = vsd::propertyAttributes(roughness);
    check(rough.label == "Roughness" && rough.hasMin && rough.hasMax &&
              std::abs(rough.min - 0.02) < 1e-9 && rough.max == 1.0 && !rough.fixed &&
              rough.format == "%.3f" && !rough.help.empty(),
          "roughness's attributes parse");
    const vsd::PropertyAttributes colour = vsd::propertyAttributes(color);
    check(colour.isColor() && !colour.hdr, "a material colour is an LDR colour");
    check(vsd::propertyAttributes(props::registry::get<vsd::Material>("transparency")).fixed,
          "transparency is fixed once a renderer is built");
    check(vsd::propertyAttributes(props::registry::get<vsd::LightState>("color")).hdr,
          "a light's colour may exceed 1");

    vsd::Config config;
    const props::property& lights = props::registry::get<vsd::Config>("lightCount");
    const vsd::PropertyAttributes lightLimits = vsd::propertyAttributes(lights);
    check(lightLimits.fixed && lightLimits.max == vsd::kMaxLights, "lightCount is capped at kMaxLights");
    check(lights.set(&config, 2) && config.lightCount == 2, "lightCount is written");
    check(!lights.set(&config, -1), "a negative light count is refused");

    vsd::FrameContext frame;
    const props::class_info frameType = props::registry::find("vsd::FrameContext");
    props::object_ref       frameRef  = frameType.bind(&frame);
    check(frameRef.set("exposure", 2.0) && frame.exposure == 2.0f,
          "a FrameContext found by class name is written through an object_ref");

    vsd::DofSettings dof;
    check(props::registry::get<vsd::DofSettings>("blades").set(&dof, 6) && dof.blades == 6,
          "DofSettings is registered");

    if (failures == 0) std::printf("properties_check: all checks passed\n");
    return failures == 0 ? 0 : 1;
}

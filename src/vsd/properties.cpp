#include "properties.hpp"

#include <mutex>
#include <string_view>

namespace vsd {

namespace {

// props lists a class's properties by name; a panel wants them in the order
// they are declared here. Each one gets an order=N attribute that
// orderedProperties() sorts by.
template <class T>
class Describe {
public:
    explicit Describe(const char* className) : builder_(props::registry::class_<T>(className)) {}

    template <class V>
    Describe& prop(const char* name, V T::*member, const std::string& attributes) {
        const std::string withOrder = attributes + ";order=" + std::to_string(next_++);
        builder_.prop(name, member, withOrder.c_str());
        return *this;
    }

private:
    props::registry::class_builder<T> builder_;
    int                               next_ = 0;
};

void registerMaterial() {
    Describe<Material>("vsd::Material")
        .prop("color", &Material::color,
              "label=Base colour;editor=color;"
              "help=Linear RGB. Multiplies the base colour map when there is one.")
        .prop("metallic", &Material::metallic, "label=Metallic;min=0;max=1;format=%.3f")
        .prop("roughness", &Material::roughness,
              "label=Roughness;min=0.02;max=1;format=%.3f;"
              "help=Floored at 0.02 on the way to the instance and at 0.03 in the shader:\n"
              "a perfect mirror makes the specular lobe a division by zero.")
        .prop("transparency", &Material::transparency,
              "label=Transparency;min=0;max=1;format=%.3f;fixed=1;"
              "help=0 is opaque. Fixed once the renderer is built: it decides which\n"
              "instance array a surface lives in, how draws are batched, and whether\n"
              "a shadow transmittance pass exists at all.")
        .prop("blur", &Material::blur,
              "label=Frost;min=0;max=1;format=%.3f;"
              "help=How much the view through a transparent surface is scattered.\n"
              "Also softens the shadow it casts.");
}

void registerLight() {
    Describe<LightState>("vsd::LightState")
        .prop("position", &LightState::position, "label=Position;step=0.1")
        .prop("color", &LightState::color, "label=Colour;editor=color;hdr=1")
        .prop("intensity", &LightState::intensity,
              "label=Intensity;min=0;max=50;log=1;format=%.2f");
}

void registerFrame() {
    Describe<FrameContext>("vsd::FrameContext")
        .prop("ambientColor", &FrameContext::ambientColor,
              "label=Ambient colour;editor=color;hdr=1")
        .prop("ambientIntensity", &FrameContext::ambientIntensity,
              "label=Ambient intensity;min=0;max=2;format=%.3f")
        .prop("exposure", &FrameContext::exposure,
              "label=Exposure;min=0.05;max=16;log=1;format=%.3f x;"
              "help=Linear scale before the tonemap curve.")
        .prop("animationTime", &FrameContext::animationTime,
              "label=Animation time;min=0;step=0.01;format=%.2f s;"
              "help=Seconds on the glTF animation clock.");
}

void registerDof() {
    Describe<DofSettings>("vsd::DofSettings")
        .prop("enabled", &DofSettings::enabled, "label=Depth of field")
        .prop("autofocus", &DofSettings::autofocus, "label=Autofocus")
        .prop("focusDistance", &DofSettings::focusDistance,
              "label=Focus;min=0.1;max=800;log=1;format=%.2f m")
        .prop("fNumber", &DofSettings::fNumber, "label=Aperture;min=0.95;max=22;log=1;format=f/%.2g")
        .prop("sensorHeightMm", &DofSettings::sensorHeightMm,
              "label=Sensor height;min=1;max=2000;log=1;format=%.1f mm;"
              "help=Bigger sensors give shallower focus at the same field of view.")
        .prop("maxBlurPx", &DofSettings::maxBlurPx,
              "label=Max blur;min=1;max=" + std::to_string(kDofMaxRadiusPx) +
                  ";format=%.0f px")
        .prop("blades", &DofSettings::blades,
              "label=Blades;min=0;max=9;help=0 is a circular aperture, else 3 to 9 blades.")
        .prop("bladeRotationDeg", &DofSettings::bladeRotationDeg,
              "label=Rotation;min=0;max=360;format=%.0f deg")
        .prop("roundness", &DofSettings::roundness, "label=Roundness;min=0;max=1;format=%.2f")
        .prop("debugView", &DofSettings::debugView,
              "label=View;min=0;max=5;"
              "help=0 final, 1 circle of confusion, 2 near field, 3 behind, 4 tiles,\n"
              "5 focus plane.");
}

void registerConfig() {
    const std::string lights = "min=1;max=" + std::to_string(kMaxLights) + ";fixed=1;";
    Describe<Config>("vsd::Config")
        .prop("lightCount", &Config::lightCount,
              "label=Lights;" + lights + "help=How many FrameContext::lights are read.")
        .prop("shadowLightCount", &Config::shadowLightCount,
              "label=Shadow-casting lights;" + lights +
                  "help=The first this many lights cast shadows.")
        .prop("shadowSize", &Config::shadowSize,
              "label=Shadow map size;min=64;max=4096;fixed=1;help=Pixels per cube face, per light.")
        .prop("msaaSamples", &Config::msaaSamples,
              "label=MSAA samples;min=1;max=8;fixed=1;"
              "help=1, 2, 4 or 8, clamped to what the GPU supports.")
        .prop("multiview", &Config::multiview,
              "label=Multiview shadows;fixed=1;"
              "help=Render all six cube faces in one pass where the GPU supports it.")
        .prop("depthPrepass", &Config::depthPrepass,
              "label=Depth prepass;fixed=1;"
              "help=Usually faster on desktop GPUs and slower on tile-based ones.")
        .prop("frustumCulling", &Config::frustumCulling,
              "label=Frustum culling;fixed=1;"
              "help=Skip objects outside the camera or the shadow face being drawn.")
        .prop("transparentShadows", &Config::transparentShadows,
              "label=Coloured transparent shadows;fixed=1")
        .prop("shadowSoftening", &Config::shadowSoftening,
              "label=Frosted shadow softening;fixed=1")
        .prop("refraction", &Config::refraction,
              "label=Blur through frosted glass;fixed=1")
        .prop("hdrOutput", &Config::hdrOutput, "label=HDR output;fixed=1")
        .prop("vsync", &Config::vsync, "label=Vsync;fixed=1")
        .prop("validation", &Config::validation,
              "label=Validation layer;fixed=1;help=Load VK_LAYER_KHRONOS_validation if installed.")
        .prop("syncValidation", &Config::syncValidation,
              "label=Synchronization validation;fixed=1;"
              "help=With the layer: also check barriers and dependencies.")
        .prop("gpuValidation", &Config::gpuValidation,
              "label=GPU-assisted validation;fixed=1;"
              "help=With the layer: instrument shaders to catch out-of-bounds access. Slow.")
        .prop("dynamicObjects", &Config::dynamicObjects,
              "label=Movable objects;fixed=1;"
              "help=Keeps per-frame instance copies so Renderer::setObjectTransform works.")
        .prop("shadowNear", &Config::shadowNear, "label=Shadow near;min=0.01;step=0.01;fixed=1")
        .prop("shadowFar", &Config::shadowFar, "label=Shadow far;min=1;step=1;fixed=1")
        .prop("constBias", &Config::constBias,
              "label=Constant bias;min=0;step=0.0001;format=%.4f;fixed=1")
        .prop("normalBias", &Config::normalBias,
              "label=Normal bias;min=0;step=0.001;format=%.3f;fixed=1")
        .prop("pcfTexelRadius", &Config::pcfTexelRadius,
              "label=Shadow filter radius;min=0;max=8;format=%.2f texels;fixed=1")
        .prop("frostTexelRadius", &Config::frostTexelRadius,
              "label=Frost shadow radius;min=0;max=128;format=%.0f texels;fixed=1")
        .prop("shaderDir", &Config::shaderDir,
              "label=Shader directory;fixed=1;"
              "help=Where demo.spv and friends are. Empty searches the usual places.");
}

bool readNumber(std::string_view text, double& out) {
    return props::aux::from_text(std::string(text), out);
}

}  // namespace

void registerProperties() {
    static std::once_flag once;
    std::call_once(once, [] {
        registerMaterial();
        registerLight();
        registerFrame();
        registerDof();
        registerConfig();
    });
}

PropertyAttributes propertyAttributes(const props::property& property) {
    PropertyAttributes out;
    std::string_view text = property.atributes;
    while (!text.empty()) {
        const size_t           end  = text.find(';');
        const std::string_view item = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);

        const size_t equals = item.find('=');
        if (equals == std::string_view::npos) continue;
        const std::string_view key   = item.substr(0, equals);
        const std::string_view value = item.substr(equals + 1);

        if (key == "label") out.label = value;
        else if (key == "help") out.help = value;
        else if (key == "format") out.format = value;
        else if (key == "editor") out.editor = value;
        else if (key == "min") out.hasMin = readNumber(value, out.min);
        else if (key == "max") out.hasMax = readNumber(value, out.max);
        else if (key == "step") out.hasStep = readNumber(value, out.step);
        else if (key == "log") out.logarithmic = value == "1";
        else if (key == "hdr") out.hdr = value == "1";
        else if (key == "fixed") out.fixed = value == "1";
        else if (key == "order") {
            double order = 0.0;
            if (readNumber(value, order)) out.order = static_cast<int>(order);
        }
    }
    if (out.label.empty()) out.label = property.name;
    return out;
}

}  // namespace vsd

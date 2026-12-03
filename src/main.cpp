#include "app.hpp"
#include "vsd/camera.hpp"
#include "vsd/config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#ifdef __EMSCRIPTEN__
#include "web/web_gpu.hpp"

#include <emscripten/emscripten.h>
#endif

namespace {

void printUsage(const char* program) {
    std::cout
        << "Usage: " << program << " [options]\n\n"
        << "A JSON-defined scene of PBR-shaded primitives, lit by ambient light plus one\n"
        << "animated point light that casts omnidirectional (cubemap) shadows.\n\n"
        << "Options:\n"
        << "  --width N            window width           (default 1600)\n"
        << "  --height N           window height          (default 900)\n"
        << "  --scene NAME|PATH    JSON scene to load    (default \"default\")\n"
        << "  --boxes N            override a scatter block's object count\n"
        << "  --seed N             override a scatter block's RNG seed\n"
        << "  --shadow-size N      shadow cube face size  (default 512)\n"
        << "  --msaa N             1, 2, 4 or 8           (default 4)\n"
        << "  --lights N           animated point lights, 1-8 (default 3)\n"
        << "  --shadow-lights N    how many of them cast shadows, 0-lights (default: all)\n"
        << "  --no-multiview       render the 6 shadow faces in 6 passes, not 1\n"
        << "  --no-transparent-shadows  transparent objects cast no shadow at all\n"
        << "  --no-shadow-softening     frosted materials cast sharp-edged shadows\n"
        << "  --no-refraction           frosted materials do not blur the view through them\n"
        << "  --hdr                     present in an HDR colour space if the surface offers one\n"
        << "  --exposure N              linear exposure before the tonemap curve (default 1)\n"
        << "  --camera X,Y,Z            start the camera here, still, instead of orbiting\n"
        << "  --look-at X,Y,Z           point the camera faces (default 0,3,0)\n"
        << "  --no-ui                   do not draw the ImGui panel\n"
        << "  --bench-repeat N          benchmarking: render each frame's passes N times\n"
        << "  --animation-time N        hold the glTF animation clock at N seconds\n"
        << "  --frost-radius N          scatter width at full frosting, in shadow texels\n"
        << "  --dof                     start with depth of field on\n"
        << "  --no-dof                  build no depth of field at all\n"
        << "  --dof-standby             build depth of field, start with it off\n"
        << "  --dof-force-passes        run the blur passes even when nothing blurs\n"
        << "  --dof-cycle N             toggle depth of field every N frames\n"
        << "  --focus-distance M        manual focus at M metres (default: autofocus)\n"
        << "  --aperture N              f-number, 0.95 to 22     (default 2.8)\n"
        << "  --sensor-height MM        sensor format, 1 to 2000 (default 1200, a miniature)\n"
        << "  --max-blur PX             blur radius cap, 0 to 48 (default 24)\n"
        << "  --blades N                aperture blades, 0 = circular or 3 to 9\n"
        << "  --dof-debug N             0 final, 1 CoC, 2 near, 3 behind, 4 tiles, 5 focus\n"
        << "  --depth-prepass      add a depth-only subpass before shading\n"
        << "  --stats              report average GPU time per pass on exit\n"
        << "  --no-culling         draw every object in every pass (frustum culling off)\n"
        << "  --no-vsync           prefer IMMEDIATE present mode\n"
        << "  --validation         force validation layers on\n"
        << "  --no-validation      force validation layers off\n"
        << "  --gpu-validation     validation plus GPU-assisted checks (slow)\n"
        << "  --no-sync-validation validation without synchronization checks\n"
        << "  --strict-validation  validation on; exit 1 if the layer reported any error\n"
        << "  --frames N           render N frames then exit (fixed 60Hz timestep)\n"
        << "  --screenshot FILE    write the final frame as a 24-bit BMP\n"
        << "  -h, --help           show this help\n";
}

// Returns false if the value is missing or unparseable.
bool nextValue(int argc, char** argv, int& i, const char* option, std::string& out) {
    if (i + 1 >= argc) {
        std::cerr << "error: " << option << " needs a value\n";
        return false;
    }
    out = argv[++i];
    return true;
}

bool parseUint(const std::string& text, const char* option, uint32_t& out) {
    try {
        out = static_cast<uint32_t>(std::stoul(text));
    } catch (const std::exception&) {
        std::cerr << "error: " << option << " expects a number, got '" << text << "'\n";
        return false;
    }
    return true;
}

bool parseFloat(const std::string& text, const char* option, float& out) {
    try {
        out = std::stof(text);
    } catch (const std::exception&) {
        std::cerr << "error: " << option << " expects a number, got '" << text << "'\n";
        return false;
    }
    return true;
}

// Three comma-separated numbers, nothing else: "1,2.5,-3".
bool parseVec3(const std::string& text, const char* option, glm::vec3& out) {
    size_t start = 0;
    for (int axis = 0; axis < 3; ++axis) {
        const size_t comma = text.find(',', start);
        const bool   last  = axis == 2;
        if (last != (comma == std::string::npos)) break;
        const std::string part = text.substr(start, last ? std::string::npos : comma - start);
        size_t used = 0;
        try {
            out[axis] = std::stof(part, &used);
        } catch (const std::exception&) {
            break;
        }
        if (used != part.size() || !std::isfinite(out[axis])) break;
        if (last) return true;
        start = comma + 1;
    }
    std::cerr << "error: " << option << " expects X,Y,Z, got '" << text << "'\n";
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    vsd::Config config;
#ifdef DEMO_DEBUG
    config.validation = true;
#endif

    bool dofCycleGiven = false;
    bool shadowLightsGiven = false;
    bool strictValidation = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string       value;

        auto uintOption = [&](uint32_t& target) {
            return nextValue(argc, argv, i, arg.c_str(), value) &&
                   parseUint(value, arg.c_str(), target);
        };

        auto floatOption = [&](float& target) {
            return nextValue(argc, argv, i, arg.c_str(), value) &&
                   parseFloat(value, arg.c_str(), target);
        };

        if (arg == "-h" || arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "--width") {
            if (!uintOption(config.windowWidth)) return 1;
        } else if (arg == "--height") {
            if (!uintOption(config.windowHeight)) return 1;
        } else if (arg == "--lights") {
            if (!uintOption(config.lightCount)) return 1;
        } else if (arg == "--shadow-lights") {
            if (!uintOption(config.shadowLightCount)) return 1;
            shadowLightsGiven = true;
        } else if (arg == "--bench-repeat") {
            if (!uintOption(config.benchRepeat)) return 1;
            if (config.benchRepeat < 1) {
                std::cerr << "error: --bench-repeat must be at least 1\n";
                return 1;
            }
        } else if (arg == "--boxes") {
            if (!uintOption(config.boxCount)) return 1;
        } else if (arg == "--seed") {
            if (!uintOption(config.seed)) return 1;
        } else if (arg == "--shadow-size") {
            if (!uintOption(config.shadowSize)) return 1;
        } else if (arg == "--msaa") {
            if (!uintOption(config.msaaSamples)) return 1;
        } else if (arg == "--scene") {
            if (!nextValue(argc, argv, i, arg.c_str(), value)) return 1;
            config.scenePath = value;
        } else if (arg == "--frames") {
            uint32_t frames = 0;
            if (!uintOption(frames)) return 1;
            config.frameLimit = static_cast<int>(frames);
        } else if (arg == "--screenshot") {
            if (!nextValue(argc, argv, i, arg.c_str(), value)) return 1;
            config.screenshotPath = value;
        } else if (arg == "--animation-time") {
            if (!floatOption(config.animationTime)) return 1;
        } else if (arg == "--camera" || arg == "--look-at") {
            glm::vec3 point{0.0f};
            if (!nextValue(argc, argv, i, arg.c_str(), value) ||
                !parseVec3(value, arg.c_str(), point)) {
                return 1;
            }
            (arg == "--camera" ? config.cameraPosition : config.cameraLookAt) = point;
        } else if (arg == "--no-ui") {
            config.ui = false;
        } else if (arg == "--hdr") {
            config.hdrOutput = true;
        } else if (arg == "--exposure") {
            if (!floatOption(config.exposure)) return 1;
        } else if (arg == "--no-refraction") {
            config.refraction = false;
        } else if (arg == "--no-shadow-softening") {
            config.shadowSoftening = false;
        } else if (arg == "--frost-radius") {
            if (!floatOption(config.frostTexelRadius)) return 1;
        } else if (arg == "--no-transparent-shadows") {
            config.transparentShadows = false;
        } else if (arg == "--no-multiview") {
            config.multiview = false;
        } else if (arg == "--dof") {
            config.dof.enabled = true;
        } else if (arg == "--no-dof") {
            config.noDof = true;
        } else if (arg == "--dof-standby") {
            config.dofStandby = true;
        } else if (arg == "--dof-force-passes") {
            config.dofForcePasses = true;
        } else if (arg == "--dof-cycle") {
            // The int fields are what ImGui edits; parse through the unsigned
            // helper the same way --frames does.
            uint32_t frames = 0;
            if (!uintOption(frames)) return 1;
            config.dofCycle = static_cast<int>(std::min(frames, uint32_t{1u << 30}));
            dofCycleGiven   = true;
        } else if (arg == "--focus-distance") {
            if (!floatOption(config.dof.focusDistance)) return 1;
            config.dof.autofocus = false;
        } else if (arg == "--aperture") {
            if (!floatOption(config.dof.fNumber)) return 1;
        } else if (arg == "--sensor-height") {
            if (!floatOption(config.dof.sensorHeightMm)) return 1;
        } else if (arg == "--max-blur") {
            if (!floatOption(config.dof.maxBlurPx)) return 1;
        } else if (arg == "--blades") {
            uint32_t blades = 0;
            if (!uintOption(blades)) return 1;
            config.dof.blades = static_cast<int>(std::min(blades, uint32_t{1000}));
        } else if (arg == "--dof-debug") {
            uint32_t view = 0;
            if (!uintOption(view)) return 1;
            config.dof.debugView = static_cast<int>(std::min(view, uint32_t{1000}));
        } else if (arg == "--depth-prepass") {
            config.depthPrepass = true;
        } else if (arg == "--no-depth-prepass") {
            config.depthPrepass = false;
        } else if (arg == "--stats") {
            config.stats = true;
        } else if (arg == "--no-culling") {
            config.frustumCulling = false;
        } else if (arg == "--no-vsync") {
            config.vsync = false;
        } else if (arg == "--validation") {
            config.validation = true;
        } else if (arg == "--no-validation") {
            config.validation = false;
        } else if (arg == "--gpu-validation") {
            config.validation    = true;
            config.gpuValidation = true;
        } else if (arg == "--no-sync-validation") {
            config.syncValidation = false;
        } else if (arg == "--strict-validation") {
            config.validation = true;
            strictValidation  = true;
        } else {
            std::cerr << "error: unknown option '" << arg << "'\n\n";
            printUsage(argv[0]);
            return 1;
        }
    }

    if (config.msaaSamples != 1 && config.msaaSamples != 2 && config.msaaSamples != 4 &&
        config.msaaSamples != 8) {
        std::cerr << "error: --msaa must be 1, 2, 4 or 8 (got " << config.msaaSamples << ")\n";
        return 1;
    }
    if (config.shadowSize == 0 || (config.shadowSize & (config.shadowSize - 1)) != 0) {
        std::cerr << "error: --shadow-size must be a power of two (got " << config.shadowSize
                  << ")\n";
        return 1;
    }
    if (!(config.exposure > 0.0f) || config.exposure > 64.0f) {
        std::cerr << "error: --exposure must be greater than 0 and at most 64 (got "
                  << config.exposure << ")\n";
        return 1;
    }
    // Manual movement keeps the camera above the ground plane, so a start below
    // that line would be lifted on the first frame and the capture would not be
    // the view asked for.
    if (config.cameraPosition && config.cameraPosition->y < vsd::kCameraMinHeight) {
        std::cerr << "error: --camera height must be at least " << vsd::kCameraMinHeight
                  << " (got " << config.cameraPosition->y << ")\n";
        return 1;
    }
    if (config.cameraPosition && config.cameraLookAt &&
        glm::distance(*config.cameraPosition, *config.cameraLookAt) < 1e-3f) {
        std::cerr << "error: --camera and --look-at name the same point\n";
        return 1;
    }
    if (dofCycleGiven && config.dofCycle <= 0) {
        std::cerr << "error: --dof-cycle must be at least 1\n";
        return 1;
    }
    // Negated comparisons so a NaN fails them too.
    if (!(config.dof.focusDistance > 0.0f) || !std::isfinite(config.dof.focusDistance)) {
        std::cerr << "error: --focus-distance must be a positive number of metres (got "
                  << config.dof.focusDistance << ")\n";
        return 1;
    }
    if (!(config.dof.fNumber >= 0.95f && config.dof.fNumber <= 22.0f)) {
        std::cerr << "error: --aperture must be between 0.95 and 22 (got " << config.dof.fNumber
                  << ")\n";
        return 1;
    }
    if (!(config.dof.sensorHeightMm >= 1.0f && config.dof.sensorHeightMm <= 2000.0f)) {
        std::cerr << "error: --sensor-height must be between 1 and 2000 mm (got "
                  << config.dof.sensorHeightMm << ")\n";
        return 1;
    }
    if (!(config.dof.maxBlurPx >= 0.0f && config.dof.maxBlurPx <= vsd::kDofMaxRadiusPx)) {
        std::cerr << "error: --max-blur must be between 0 and " << vsd::kDofMaxRadiusPx
                  << " pixels (got " << config.dof.maxBlurPx << ")\n";
        return 1;
    }
    if (config.dof.blades != 0 && (config.dof.blades < 3 || config.dof.blades > 9)) {
        std::cerr << "error: --blades must be 0 (circular) or 3 to 9 (got " << config.dof.blades
                  << ")\n";
        return 1;
    }
    if (config.dof.debugView < 0 || config.dof.debugView > 5) {
        std::cerr << "error: --dof-debug must be 0 to 5 (got " << config.dof.debugView << ")\n";
        return 1;
    }
    if (config.noDof && (config.dof.enabled || config.dofStandby || config.dofForcePasses ||
                         config.dofCycle > 0)) {
        std::cerr << "note: --no-dof overrides the other depth-of-field options\n";
        config.dof.enabled = false;
        config.dofStandby = false;
        config.dofForcePasses = false;
        config.dofCycle = 0;
    }
    if (config.lightCount < 1 || config.lightCount > vsd::kMaxLights) {
        std::cerr << "error: --lights must be between 1 and " << vsd::kMaxLights << "\n";
        return 1;
    }
    if (!shadowLightsGiven) config.shadowLightCount = config.lightCount;
    if (config.shadowLightCount > config.lightCount) {
        std::cerr << "error: --shadow-lights cannot exceed --lights (" << config.lightCount
                  << ")\n";
        return 1;
    }
    // A screenshot needs a frame budget so we know which frame to capture.
    if (!config.screenshotPath.empty() && config.frameLimit <= 0) {
        config.frameLimit = 60;
    }

#ifdef __EMSCRIPTEN__
    // The device arrives asynchronously, so the App is built in the callback
    // and outlives main(): the page's animation loop drives it from then on.
    vsd::requestWebGpu([config](const std::string& error) {
        if (!error.empty()) {
            std::cerr << "error: " << error << "\n";
            EM_ASM({ if (Module.onFatal) Module.onFatal(UTF8ToString($0)); }, error.c_str());
            return;
        }
        try {
            auto* app = new vsd::App(config);
            app->run();
            EM_ASM({ if (Module.onStarted) Module.onStarted(); });
        } catch (const std::exception& failure) {
            std::cerr << "error: " << failure.what() << "\n";
            EM_ASM({ if (Module.onFatal) Module.onFatal(UTF8ToString($0)); }, failure.what());
        }
    });
    return 0;
#else
    try {
        vsd::App app(config);
        app.run();
        if (strictValidation) {
            if (!app.validationActive()) {
                std::cerr << "error: --strict-validation, but the validation layer "
                             "could not be loaded\n";
                return 1;
            }
            const uint32_t errors = app.validationErrorCount();
            std::cout << "validation: " << errors << " error" << (errors == 1 ? "" : "s")
                      << "\n";
            if (errors > 0) return 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
    return 0;
#endif
}

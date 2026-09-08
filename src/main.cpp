#include "app.hpp"
#include "config.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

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
        << "  --shadow-size N      shadow cube face size  (default 1024)\n"
        << "  --msaa N             1, 2, 4 or 8           (default 4)\n"
        << "  --no-multiview       render the 6 shadow faces in 6 passes, not 1\n"
        << "  --no-transparent-shadows  transparent objects cast no shadow at all\n"
        << "  --no-shadow-softening     frosted materials cast sharp-edged shadows\n"
        << "  --no-refraction           frosted materials do not blur the view through them\n"
        << "  --hdr                     present in an HDR colour space if the surface offers one\n"
        << "  --exposure N              linear exposure before the tonemap curve (default 1)\n"
        << "  --frost-radius N          scatter width at full frosting, in shadow texels\n"
        << "  --depth-prepass      add a depth-only subpass before shading\n"
        << "  --stats              report average GPU time per pass on exit\n"
        << "  --no-vsync           prefer IMMEDIATE present mode\n"
        << "  --validation         force validation layers on\n"
        << "  --no-validation      force validation layers off\n"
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

}  // namespace

int main(int argc, char** argv) {
    vsd::Config config;
#ifdef DEMO_DEBUG
    config.validation = true;
#endif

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
        } else if (arg == "--depth-prepass") {
            config.depthPrepass = true;
        } else if (arg == "--no-depth-prepass") {
            config.depthPrepass = false;
        } else if (arg == "--stats") {
            config.stats = true;
        } else if (arg == "--no-vsync") {
            config.vsync = false;
        } else if (arg == "--validation") {
            config.validation = true;
        } else if (arg == "--no-validation") {
            config.validation = false;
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
    // A screenshot needs a frame budget so we know which frame to capture.
    if (!config.screenshotPath.empty() && config.frameLimit <= 0) {
        config.frameLimit = 60;
    }

    try {
        vsd::App app(config);
        app.run();
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
    return 0;
}

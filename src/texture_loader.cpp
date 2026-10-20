#include "texture_loader.hpp"

#define STB_IMAGE_IMPLEMENTATION
// The decoder is fed from memory in every case - a GLB keeps its images in a
// buffer view, and a .gltf's neighbouring files are read by readBinaryFile so
// that one error message covers both. stb_image's own stdio path would be a
// second way to fail with a worse message.
#define STBI_NO_STDIO
// Formats a glTF file is not allowed to reference. Dropping them is not about
// code size: it means a file claiming to be a PNG and decoding as something
// else is an error rather than a surprise.
#define STBI_NO_PSD
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include <stb_image.h>

#include <fstream>
#include <stdexcept>

namespace vsd {
namespace {

// Decodes one base64 character, or -1 for anything that is not one. Whitespace
// is legal inside a base64 payload and is simply skipped by the caller.
int base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

TextureImage decodeTextureImage(const void* bytes, size_t size, const std::string& name) {
    int width    = 0;
    int height   = 0;
    int channels = 0;
    stbi_uc* pixels =
        stbi_load_from_memory(static_cast<const stbi_uc*>(bytes), static_cast<int>(size),
                              &width, &height, &channels, STBI_rgb_alpha);
    if (pixels == nullptr) {
        const char* reason = stbi_failure_reason();
        throw std::runtime_error("texture " + name + ": could not decode (" +
                                 (reason ? reason : "unknown format") + ")");
    }

    struct Guard {
        stbi_uc* pixels;
        ~Guard() { stbi_image_free(pixels); }
    } guard{pixels};

    if (width <= 0 || height <= 0) {
        throw std::runtime_error("texture " + name + ": decoded to an empty image");
    }

    TextureImage image;
    image.name   = name;
    image.width  = static_cast<uint32_t>(width);
    image.height = static_cast<uint32_t>(height);
    image.pixels.assign(pixels, pixels + static_cast<size_t>(width) * height * 4);
    return image;
}

std::vector<uint8_t> readBinaryFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("could not open " + path);

    const std::streamoff size = file.tellg();
    if (size < 0) throw std::runtime_error("could not size " + path);
    file.seekg(0);

    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(bytes.data()), size)) {
        throw std::runtime_error("could not read " + path);
    }
    return bytes;
}

bool decodeDataUri(const std::string& uri, std::vector<uint8_t>& out) {
    if (uri.rfind("data:", 0) != 0) return false;

    // data:[<mediatype>][;base64],<data>. Only the base64 form can carry a PNG,
    // so a percent-encoded payload is rejected rather than half-handled.
    const size_t comma = uri.find(',');
    if (comma == std::string::npos) {
        throw std::runtime_error("malformed data: URI (no comma)");
    }
    if (uri.find(";base64", 0) == std::string::npos || uri.find(";base64", 0) > comma) {
        throw std::runtime_error("data: URI is not base64-encoded");
    }

    out.clear();
    out.reserve((uri.size() - comma) * 3 / 4);

    uint32_t accumulator = 0;
    int      bits        = 0;
    for (size_t i = comma + 1; i < uri.size(); ++i) {
        const char c = uri[i];
        if (c == '=') break;
        const int value = base64Value(c);
        if (value < 0) {
            // Whitespace is permitted between quantums; anything else is not.
            if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
            throw std::runtime_error("data: URI contains invalid base64");
        }
        accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((accumulator >> bits) & 0xffu));
        }
    }
    return true;
}

std::string decodeUriPath(const std::string& uri) {
    std::string path;
    path.reserve(uri.size());
    for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
            const int high = hexValue(uri[i + 1]);
            const int low  = hexValue(uri[i + 2]);
            if (high >= 0 && low >= 0) {
                path.push_back(static_cast<char>(high * 16 + low));
                i += 2;
                continue;
            }
        }
        path.push_back(uri[i]);
    }
    return path;
}

}  // namespace vsd

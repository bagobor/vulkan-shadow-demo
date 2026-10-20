#pragma once

#include "scene.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vsd {

// Turning the bytes a glTF file points at into pixels a VkImage can take.
//
// Kept apart from gltf_loader.cpp for one reason: stb_image is a header-only
// library whose implementation must be compiled in exactly one translation
// unit, and gltf_loader.cpp already spends that privilege on cgltf. Splitting
// them also keeps the decoder testable without a glTF file in hand.

// Decodes PNG / JPEG (and whatever else stb_image handles) into tightly packed
// RGBA8. `name` appears in the exception message and nowhere else.
//
// Everything is expanded to four channels even when the source has one or
// three: a Vulkan implementation need not support the three-channel formats at
// all, and a one-byte-per-texel format would need its own descriptor plumbing
// to save memory this demo is not short of.
TextureImage decodeTextureImage(const void* bytes, size_t size, const std::string& name);

// Reads a whole file into memory. Throws std::runtime_error naming the path.
std::vector<uint8_t> readBinaryFile(const std::string& path);

// True when `uri` is an RFC 2397 data: URI, in which case its base64 payload is
// decoded into `out`. A glTF file may inline an image this way instead of
// pointing at a neighbouring file.
bool decodeDataUri(const std::string& uri, std::vector<uint8_t>& out);

// Percent-decodes a URI reference into the path it names. glTF requires URI
// encoding, so a file called "base colour.png" arrives as "base%20colour.png".
std::string decodeUriPath(const std::string& uri);

}  // namespace vsd

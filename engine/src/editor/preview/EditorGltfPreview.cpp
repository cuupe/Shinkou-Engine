#include "shinkou/editor/EditorGltfPreview.h"
#include "PreviewRevision.h"
#include "SkeletonPreview.h"
#include "shinkou/data/Json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace shinkou::editor {
namespace {
using JsonValue = data::Value;
using JsonParser = data::JsonParser;

constexpr std::size_t kMaxSourceBytes = 128u * 1024u * 1024u;
constexpr std::size_t kMaxJsonDepth = 32;
constexpr std::size_t kMaxJsonArrayEntries = 500000;
constexpr std::size_t kMaxJsonObjectEntries = 4096;
constexpr std::size_t kMaxStringBytes = 1u * 1024u * 1024u;
constexpr std::size_t kMaxVertices = 500000;
constexpr std::size_t kMaxTriangles = 1000000;
constexpr std::size_t kMaxWireSegments = 8192;
constexpr std::size_t kMaxBufferBytes = 128u * 1024u * 1024u;
constexpr std::size_t kMaxModelMetadataEntries = 4096;
constexpr std::size_t kMaxAnimationKeys = 65536;
// Many channels can share the same source accessors. Bound decoded tracks,
// keys and tangents independently of the glTF buffer byte limit.
constexpr std::size_t kMaxAnimationBytes = 64u * 1024u * 1024u;
constexpr float kMaxAnimationDuration = 3600.0f;
constexpr std::size_t kMaxImageArtifactBytes = 32u * 1024u * 1024u;
constexpr std::size_t kMaxImageArtifactTotalBytes = 64u * 1024u * 1024u;

struct BufferViewDesc {
    std::size_t buffer{0};
    std::size_t byteOffset{0};
    std::size_t byteLength{0};
    std::size_t byteStride{0};
};

struct AccessorDesc {
    std::size_t bufferView{0};
    std::size_t byteOffset{0};
    std::size_t count{0};
    std::uint32_t componentType{0};
    std::string type;
    bool normalized{false};
};

struct Geometry {
    std::vector<math::Vec3> vertices;
    std::vector<math::Vec2> textureCoordinates;
    std::vector<math::Vec3> normals;
    std::vector<std::uint32_t> indices;
    std::vector<animation::BoneIndex> vertexBones;
    bool hasTextureCoordinates{false};
    bool hasNormals{false};
};

const JsonValue *member(const JsonValue &value, std::string_view name) {
    if (value.kind() != JsonValue::Kind::Object)
        return nullptr;
    const auto found = value.object_items().find(name);
    return found == value.object_items().end() ? nullptr : &found->second;
}

bool number_to_size(const JsonValue *value, std::size_t maximum, std::size_t &output) {
    if (!value || value->kind() != JsonValue::Kind::Number || value->number_or() < 0.0 ||
        !std::isfinite(value->number_or()) || std::floor(value->number_or()) != value->number_or() ||
        value->number_or() > static_cast<double>(maximum))
        return false;
    output = static_cast<std::size_t>(value->number_or());
    return true;
}

bool number_to_u32(const JsonValue *value, std::uint32_t &output) {
    std::size_t parsed = 0;
    if (!number_to_size(value, std::numeric_limits<std::uint32_t>::max(), parsed))
        return false;
    output = static_cast<std::uint32_t>(parsed);
    return true;
}

bool string_value(const JsonValue *value, std::string &output) {
    if (!value || value->kind() != JsonValue::Kind::String)
        return false;
    output = value->string_or();
    return true;
}

bool number_to_float(const JsonValue *value, float minimum, float maximum, float &output) {
    if (!value || value->kind() != JsonValue::Kind::Number || !std::isfinite(value->number_or()) ||
        value->number_or() < static_cast<double>(minimum) ||
        value->number_or() > static_cast<double>(maximum))
        return false;
    output = static_cast<float>(value->number_or());
    return std::isfinite(output);
}

bool boolean_value(const JsonValue *value, bool &output) {
    if (!value || value->kind() != JsonValue::Kind::Boolean)
        return false;
    output = value->bool_or();
    return true;
}

bool optional_string(const JsonValue &object, std::string_view name, std::string &output,
                     std::string &error) {
    const auto *value = member(object, name);
    if (!value)
        return true;
    if (!string_value(value, output)) {
        error = "glTF " + std::string(name) + " must be a string";
        return false;
    }
    return true;
}

bool optional_index(const JsonValue &object, std::string_view name, std::size_t maximum,
                    std::int32_t &output, std::string &error) {
    const auto *value = member(object, name);
    if (!value)
        return true;
    std::size_t parsed = 0;
    if (!number_to_size(value, maximum, parsed) ||
        parsed > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        error = "glTF " + std::string(name) + " index is invalid";
        return false;
    }
    output = static_cast<std::int32_t>(parsed);
    return true;
}

bool project_relative_image_uri(std::string_view uri) {
    if (uri.empty() || uri.rfind("data:", 0) == 0)
        return true;
    if (uri.find("://") != std::string_view::npos || uri.find('\0') != std::string_view::npos)
        return false;
    const std::filesystem::path path{std::string(uri)};
    if (path.is_absolute())
        return false;
    const auto normalized = path.lexically_normal().generic_string();
    return normalized != ".." && normalized.rfind("../", 0) != 0;
}

bool parse_image_metadata(const JsonValue &value, std::vector<EditorModelImagePreview> &output,
                          std::string &error) {
    if (value.kind() != JsonValue::Kind::Object) {
        error = "glTF image is not an object";
        return false;
    }
    EditorModelImagePreview image;
    if (!optional_string(value, "name", image.name, error) ||
        !optional_string(value, "uri", image.uri, error) ||
        !optional_string(value, "mimeType", image.mimeType, error) ||
        !optional_index(value, "bufferView", std::numeric_limits<std::size_t>::max(),
                        image.bufferView, error))
        return false;
    if (!project_relative_image_uri(image.uri)) {
        error = "glTF image URI is not project-relative";
        return false;
    }
    if (image.uri.empty() && image.bufferView < 0) {
        error = "glTF image has neither a URI nor a bufferView";
        return false;
    }
    output.push_back(std::move(image));
    return true;
}

bool parse_texture_metadata(const JsonValue &value, std::size_t imageCount,
                            std::size_t samplerCount,
                            std::vector<EditorModelTexturePreview> &output, std::string &error) {
    if (value.kind() != JsonValue::Kind::Object) {
        error = "glTF texture is not an object";
        return false;
    }
    EditorModelTexturePreview texture;
    if (!optional_string(value, "name", texture.name, error) ||
        !optional_index(value, "source", imageCount == 0 ? 0 : imageCount - 1, texture.source,
                        error) ||
        !optional_index(value, "sampler", samplerCount == 0 ? 0 : samplerCount - 1, texture.sampler,
                        error))
        return false;
    if (texture.source >= 0 && static_cast<std::size_t>(texture.source) >= imageCount) {
        error = "glTF texture source is outside the image table";
        return false;
    }
    if (texture.sampler >= 0 && static_cast<std::size_t>(texture.sampler) >= samplerCount) {
        error = "glTF texture sampler is outside the sampler table";
        return false;
    }
    output.push_back(std::move(texture));
    return true;
}

bool parse_material_metadata(const JsonValue &value, std::size_t textureCount,
                             std::vector<EditorModelMaterialPreview> &output, std::string &error) {
    if (value.kind() != JsonValue::Kind::Object) {
        error = "glTF material is not an object";
        return false;
    }
    EditorModelMaterialPreview material;
    if (!optional_string(value, "name", material.name, error))
        return false;
    if (const auto *alphaMode = member(value, "alphaMode")) {
        if (!string_value(alphaMode, material.alphaMode) ||
            (material.alphaMode != "OPAQUE" && material.alphaMode != "MASK" &&
             material.alphaMode != "BLEND")) {
            error = "glTF material alphaMode is invalid";
            return false;
        }
    }
    if (const auto *doubleSided = member(value, "doubleSided")) {
        if (!boolean_value(doubleSided, material.doubleSided)) {
            error = "glTF material doubleSided is invalid";
            return false;
        }
    }
    if (const auto *pbr = member(value, "pbrMetallicRoughness")) {
        if (pbr->kind() != JsonValue::Kind::Object) {
            error = "glTF material PBR block is invalid";
            return false;
        }
        if (const auto *baseColor = member(*pbr, "baseColorFactor")) {
            if (baseColor->kind() != JsonValue::Kind::Array || baseColor->array_items().size() != 4u) {
                error = "glTF baseColorFactor must contain four values";
                return false;
            }
            for (std::size_t index = 0; index < 4u; ++index) {
                if (!number_to_float(&baseColor->array_items()[index], 0.0f, 1.0f,
                                     material.baseColorFactor[index])) {
                    error = "glTF baseColorFactor contains an invalid value";
                    return false;
                }
            }
        }
        if (const auto *metallic = member(*pbr, "metallicFactor")) {
            if (!number_to_float(metallic, 0.0f, 1.0f, material.metallicFactor)) {
                error = "glTF metallicFactor is invalid";
                return false;
            }
        }
        if (const auto *roughness = member(*pbr, "roughnessFactor")) {
            if (!number_to_float(roughness, 0.0f, 1.0f, material.roughnessFactor)) {
                error = "glTF roughnessFactor is invalid";
                return false;
            }
        }
        if (const auto *baseColorTexture = member(*pbr, "baseColorTexture")) {
            if (baseColorTexture->kind() != JsonValue::Kind::Object ||
                !optional_index(*baseColorTexture, "index",
                                textureCount == 0 ? 0 : textureCount - 1, material.baseColorTexture,
                                error))
                return false;
            if (material.baseColorTexture < 0 ||
                static_cast<std::size_t>(material.baseColorTexture) >= textureCount) {
                error = "glTF baseColorTexture index is outside the texture table";
                return false;
            }
        }
        if (const auto *metallicRoughnessTexture = member(*pbr, "metallicRoughnessTexture")) {
            if (metallicRoughnessTexture->kind() != JsonValue::Kind::Object) {
                error = "glTF metallicRoughnessTexture is not an object";
                return false;
            }
            if (!optional_index(*metallicRoughnessTexture, "index",
                                textureCount == 0 ? 0 : textureCount - 1,
                                material.metallicRoughnessTexture, error)) {
                error = "glTF metallicRoughnessTexture index is invalid";
                return false;
            }
            if (material.metallicRoughnessTexture < 0 ||
                static_cast<std::size_t>(material.metallicRoughnessTexture) >= textureCount) {
                error = "glTF metallicRoughnessTexture index is outside the texture table";
                return false;
            }
        }
    }
    if (const auto *normalTexture = member(value, "normalTexture")) {
        if (normalTexture->kind() != JsonValue::Kind::Object ||
            !optional_index(*normalTexture, "index", textureCount == 0 ? 0 : textureCount - 1,
                            material.normalTexture, error))
            return false;
        if (material.normalTexture < 0 ||
            static_cast<std::size_t>(material.normalTexture) >= textureCount) {
            error = "glTF normalTexture index is outside the texture table";
            return false;
        }
    }
    output.push_back(std::move(material));
    return true;
}

bool safe_add(std::size_t left, std::size_t right, std::size_t &output) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left)
        return false;
    output = left + right;
    return true;
}

bool safe_mul(std::size_t left, std::size_t right, std::size_t &output) noexcept {
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left)
        return false;
    output = left * right;
    return true;
}

bool in_range(std::size_t offset, std::size_t length, std::size_t size) noexcept {
    return offset <= size && length <= size - offset;
}

std::uint32_t read_u32_le(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8u) |
           (static_cast<std::uint32_t>(bytes[2]) << 16u) |
           (static_cast<std::uint32_t>(bytes[3]) << 24u);
}

float read_f32_le(const std::uint8_t *bytes) noexcept {
    const auto bits = read_u32_le(bytes);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool read_file_bytes(const std::filesystem::path &path, std::size_t maximum,
                     std::vector<std::uint8_t> &output, std::string &error) {
    std::error_code sizeError;
    const auto size = std::filesystem::file_size(path, sizeError);
    if (sizeError) {
        error = "model file size is unavailable";
        return false;
    }
    if (size > maximum) {
        error = "model file exceeds the 128 MiB preview limit";
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "model file cannot be opened";
        return false;
    }
    output.resize(static_cast<std::size_t>(size));
    if (!output.empty())
        file.read(reinterpret_cast<char *>(output.data()),
                  static_cast<std::streamsize>(output.size()));
    if (!file && !output.empty()) {
        error = "model file cannot be read";
        return false;
    }
    return true;
}

bool decode_base64(std::string_view input, std::vector<std::uint8_t> &output, std::string &error,
                   std::size_t maximum = kMaxBufferBytes) {
    output.clear();
    unsigned accumulator = 0;
    unsigned bits = 0;
    auto digit = [](char value) -> int {
        if (value >= 'A' && value <= 'Z')
            return value - 'A';
        if (value >= 'a' && value <= 'z')
            return value - 'a' + 26;
        if (value >= '0' && value <= '9')
            return value - '0' + 52;
        if (value == '+')
            return 62;
        if (value == '/')
            return 63;
        return -1;
    };
    for (const char value : input) {
        if (value == '=')
            break;
        const int parsed = digit(value);
        if (parsed < 0) {
            error = "unsupported glTF data URI encoding";
            return false;
        }
        accumulator = (accumulator << 6u) | static_cast<unsigned>(parsed);
        bits += 6u;
        if (bits >= 8u) {
            bits -= 8u;
            if (output.size() >= maximum) {
                error = "glTF binary payload exceeds the preview limit";
                return false;
            }
            output.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xffu));
        }
    }
    if (bits >= 6u) {
        error = "invalid glTF base64 payload";
        return false;
    }
    return true;
}

bool load_buffer(const FileSystemService &files, const std::filesystem::path &modelPath,
                 std::string_view uri, const std::vector<std::uint8_t> *embedded,
                 std::vector<std::uint8_t> &output, std::string &error) {
    if (uri.empty()) {
        if (!embedded) {
            error = "glTF buffer has no URI or embedded BIN chunk";
            return false;
        }
        output = *embedded;
        return output.size() <= kMaxBufferBytes ||
               (error = "glTF buffer exceeds the preview limit", false);
    }
    if (uri.rfind("data:", 0) == 0) {
        const auto comma = uri.find(',');
        if (comma == std::string_view::npos ||
            uri.substr(0, comma).find(";base64") == std::string_view::npos) {
            error = "glTF buffer data URI is not base64 encoded";
            return false;
        }
        return decode_base64(uri.substr(comma + 1), output, error);
    }
    if (uri.find("://") != std::string_view::npos || uri.find('\0') != std::string_view::npos) {
        error = "glTF external buffer URI is not a project-relative path";
        return false;
    }
    const std::filesystem::path uriPath{std::string(uri)};
    if (uriPath.is_absolute()) {
        error = "glTF external buffer URI is absolute";
        return false;
    }
    const auto relative = (modelPath.parent_path() / uriPath).lexically_normal();
    const auto absolute = files.resolve_existing(relative);
    if (absolute.empty()) {
        error = "glTF external buffer is outside the project or missing";
        return false;
    }
    return read_file_bytes(absolute, kMaxBufferBytes, output, error);
}

bool load_image_artifact(const FileSystemService &files, const std::filesystem::path &modelPath,
                         const EditorModelImagePreview &image,
                         const std::vector<BufferViewDesc> &views,
                         const std::vector<std::vector<std::uint8_t>> &buffers,
                         std::vector<std::uint8_t> &output, std::string &error) {
    output.clear();
    if (!image.uri.empty() && image.uri.rfind("data:", 0) == 0) {
        const auto comma = image.uri.find(',');
        if (comma == std::string::npos ||
            image.uri.substr(0, comma).find(";base64") == std::string::npos) {
            error = "glTF image data URI is not base64 encoded";
            return false;
        }
        return decode_base64(image.uri.substr(comma + 1), output, error, kMaxImageArtifactBytes);
    }
    if (image.bufferView >= 0) {
        const auto viewIndex = static_cast<std::size_t>(image.bufferView);
        if (viewIndex >= views.size() || views[viewIndex].buffer >= buffers.size()) {
            error = "glTF image bufferView is outside the buffer table";
            return false;
        }
        const auto &view = views[viewIndex];
        const auto &buffer = buffers[view.buffer];
        if (view.byteLength > kMaxImageArtifactBytes ||
            !in_range(view.byteOffset, view.byteLength, buffer.size())) {
            error = "glTF image bufferView exceeds the image artifact limit";
            return false;
        }
        output.assign(buffer.begin() + static_cast<std::ptrdiff_t>(view.byteOffset),
                      buffer.begin() +
                          static_cast<std::ptrdiff_t>(view.byteOffset + view.byteLength));
        return !output.empty() || (error = "glTF image bufferView is empty", false);
    }
    if (image.uri.empty()) {
        error = "glTF image has no payload URI or bufferView";
        return false;
    }
    if (!project_relative_image_uri(image.uri)) {
        error = "glTF image URI is not project-relative";
        return false;
    }
    const std::filesystem::path uriPath{image.uri};
    const auto relative = (modelPath.parent_path() / uriPath).lexically_normal();
    const auto absolute = files.resolve_existing(relative);
    if (absolute.empty()) {
        error = "glTF external image is outside the project or missing";
        return false;
    }
    return read_file_bytes(absolute, kMaxImageArtifactBytes, output, error);
}

bool parse_glb(const std::vector<std::uint8_t> &bytes, std::string &json,
               std::vector<std::uint8_t> &binary, std::string &error) {
    if (bytes.size() < 12 || read_u32_le(bytes.data()) != 0x46546c67u ||
        read_u32_le(bytes.data() + 4) != 2u) {
        error = "GLB header is invalid or unsupported";
        return false;
    }
    const auto declaredLength = static_cast<std::size_t>(read_u32_le(bytes.data() + 8));
    if (declaredLength < 12 || declaredLength > bytes.size() || declaredLength > kMaxSourceBytes) {
        error = "GLB length is outside the preview limit";
        return false;
    }
    std::size_t cursor = 12;
    while (cursor < declaredLength) {
        if (!in_range(cursor, 8, declaredLength)) {
            error = "GLB chunk header is truncated";
            return false;
        }
        const auto chunkLength = static_cast<std::size_t>(read_u32_le(bytes.data() + cursor));
        const auto chunkType = read_u32_le(bytes.data() + cursor + 4);
        cursor += 8;
        if (!in_range(cursor, chunkLength, declaredLength)) {
            error = "GLB chunk exceeds the container";
            return false;
        }
        if (chunkType == 0x4e4f534au) {
            if (!json.empty()) {
                error = "GLB contains multiple JSON chunks";
                return false;
            }
            json.assign(reinterpret_cast<const char *>(bytes.data() + cursor), chunkLength);
            while (!json.empty() &&
                   (json.back() == '\0' || std::isspace(static_cast<unsigned char>(json.back()))))
                json.pop_back();
        } else if (chunkType == 0x004e4942u) {
            if (!binary.empty()) {
                error = "GLB contains multiple BIN chunks";
                return false;
            }
            binary.assign(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                          bytes.begin() + static_cast<std::ptrdiff_t>(cursor + chunkLength));
        }
        cursor += chunkLength;
    }
    if (json.empty()) {
        error = "GLB has no JSON chunk";
        return false;
    }
    return true;
}

bool parse_accessor(const JsonValue &value, AccessorDesc &output, std::string &error) {
    if (value.kind() != JsonValue::Kind::Object ||
        !number_to_size(member(value, "bufferView"), kMaxJsonArrayEntries, output.bufferView) ||
        !number_to_size(member(value, "count"), kMaxVertices * 3u, output.count) ||
        !number_to_u32(member(value, "componentType"), output.componentType) ||
        !string_value(member(value, "type"), output.type)) {
        error = "glTF accessor is missing a supported descriptor";
        return false;
    }
    if (const auto *normalized = member(value, "normalized")) {
        if (!boolean_value(normalized, output.normalized)) {
            error = "glTF accessor normalized flag is invalid";
            return false;
        }
    }
    if (const auto *offset = member(value, "byteOffset")) {
        if (!number_to_size(offset, kMaxBufferBytes, output.byteOffset)) {
            error = "glTF accessor byteOffset is invalid";
            return false;
        }
    }
    return true;
}

bool parse_buffer_view(const JsonValue &value, BufferViewDesc &output, std::string &error) {
    if (value.kind() != JsonValue::Kind::Object ||
        !number_to_size(member(value, "buffer"), kMaxJsonArrayEntries, output.buffer) ||
        !number_to_size(member(value, "byteLength"), kMaxBufferBytes, output.byteLength)) {
        error = "glTF bufferView is missing a supported descriptor";
        return false;
    }
    if (const auto *offset = member(value, "byteOffset")) {
        if (!number_to_size(offset, kMaxBufferBytes, output.byteOffset)) {
            error = "glTF bufferView byteOffset is invalid";
            return false;
        }
    }
    if (const auto *stride = member(value, "byteStride")) {
        if (!number_to_size(stride, 4096, output.byteStride)) {
            error = "glTF bufferView byteStride is invalid";
            return false;
        }
    }
    return true;
}

bool read_position_accessor(const AccessorDesc &accessor, const BufferViewDesc &view,
                            const std::vector<std::vector<std::uint8_t>> &buffers,
                            const std::atomic_bool *cancel, std::vector<math::Vec3> &output,
                            std::string &error) {
    if (accessor.type != "VEC3" || accessor.componentType != 5126u || accessor.normalized ||
        accessor.count == 0 || accessor.count > kMaxVertices || view.buffer >= buffers.size()) {
        error = "glTF POSITION accessor is not a float VEC3";
        return false;
    }
    const auto &buffer = buffers[view.buffer];
    const auto stride = view.byteStride == 0 ? 12u : view.byteStride;
    if (stride < 12u) {
        error = "glTF POSITION byteStride is too small";
        return false;
    }
    std::size_t base = 0;
    if (!safe_add(view.byteOffset, accessor.byteOffset, base)) {
        error = "glTF POSITION offset overflows";
        return false;
    }
    std::size_t span = 0;
    if (!safe_mul(accessor.count - 1u, stride, span) || !safe_add(span, 12u, span) ||
        !in_range(base, span, buffer.size()) ||
        !in_range(view.byteOffset, view.byteLength, buffer.size()) || base < view.byteOffset ||
        !in_range(base - view.byteOffset, span, view.byteLength)) {
        error = "glTF POSITION accessor exceeds its bufferView";
        return false;
    }
    // Repeated small mesh instances append to the same flattened buffer.
    // Preserve geometric growth instead of reallocating for each primitive.
    if (output.size() + accessor.count > output.capacity())
        output.reserve(std::max(output.size() + accessor.count,
                                std::min(kMaxVertices, output.capacity() * 2)));
    for (std::size_t index = 0; index < accessor.count; ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "model preview cancelled";
            return false;
        }
        std::size_t offset = 0;
        if (!safe_mul(index, stride, offset) || !safe_add(base, offset, offset)) {
            error = "glTF POSITION offset overflows";
            return false;
        }
        const math::Vec3 position{read_f32_le(buffer.data() + offset),
                                  read_f32_le(buffer.data() + offset + 4),
                                  read_f32_le(buffer.data() + offset + 8)};
        if (!math::IsFinite(position.x) || !math::IsFinite(position.y) ||
            !math::IsFinite(position.z)) {
            error = "glTF POSITION contains a non-finite value";
            return false;
        }
        output.push_back(position);
    }
    return true;
}

bool read_texcoord_accessor(const AccessorDesc &accessor, const BufferViewDesc &view,
                            const std::vector<std::vector<std::uint8_t>> &buffers,
                            const std::atomic_bool *cancel, std::vector<math::Vec2> &output,
                            std::string &error) {
    if (accessor.type != "VEC2" || accessor.componentType != 5126u || accessor.count == 0 ||
        accessor.count > kMaxVertices || view.buffer >= buffers.size()) {
        error = "glTF TEXCOORD_0 accessor is not a float VEC2";
        return false;
    }
    const auto &buffer = buffers[view.buffer];
    const auto stride = view.byteStride == 0 ? 8u : view.byteStride;
    if (stride < 8u) {
        error = "glTF TEXCOORD_0 byteStride is too small";
        return false;
    }
    std::size_t base = 0;
    if (!safe_add(view.byteOffset, accessor.byteOffset, base)) {
        error = "glTF TEXCOORD_0 offset overflows";
        return false;
    }
    std::size_t span = 0;
    if (!safe_mul(accessor.count - 1u, stride, span) || !safe_add(span, 8u, span) ||
        !in_range(base, span, buffer.size()) ||
        !in_range(view.byteOffset, view.byteLength, buffer.size()) || base < view.byteOffset ||
        !in_range(base - view.byteOffset, span, view.byteLength)) {
        error = "glTF TEXCOORD_0 accessor exceeds its bufferView";
        return false;
    }
    output.reserve(output.size() + accessor.count);
    for (std::size_t index = 0; index < accessor.count; ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "model preview cancelled";
            return false;
        }
        std::size_t offset = 0;
        if (!safe_mul(index, stride, offset) || !safe_add(base, offset, offset)) {
            error = "glTF TEXCOORD_0 offset overflows";
            return false;
        }
        const math::Vec2 coordinate{read_f32_le(buffer.data() + offset),
                                    read_f32_le(buffer.data() + offset + 4)};
        if (!math::IsFinite(coordinate.x) || !math::IsFinite(coordinate.y)) {
            error = "glTF TEXCOORD_0 contains a non-finite value";
            return false;
        }
        output.push_back(coordinate);
    }
    return true;
}

bool read_normal_accessor(const AccessorDesc &accessor, const BufferViewDesc &view,
                          const std::vector<std::vector<std::uint8_t>> &buffers,
                          const std::atomic_bool *cancel, std::vector<math::Vec3> &output,
                          std::string &error) {
    if (accessor.type != "VEC3" || accessor.componentType != 5126u || accessor.count == 0 ||
        accessor.count > kMaxVertices || view.buffer >= buffers.size()) {
        error = "glTF NORMAL accessor is not a float VEC3";
        return false;
    }
    const auto &buffer = buffers[view.buffer];
    const auto stride = view.byteStride == 0 ? 12u : view.byteStride;
    if (stride < 12u) {
        error = "glTF NORMAL byteStride is too small";
        return false;
    }
    std::size_t base = 0;
    if (!safe_add(view.byteOffset, accessor.byteOffset, base)) {
        error = "glTF NORMAL offset overflows";
        return false;
    }
    std::size_t span = 0;
    if (!safe_mul(accessor.count - 1u, stride, span) || !safe_add(span, 12u, span) ||
        !in_range(base, span, buffer.size()) ||
        !in_range(view.byteOffset, view.byteLength, buffer.size()) || base < view.byteOffset ||
        !in_range(base - view.byteOffset, span, view.byteLength)) {
        error = "glTF NORMAL accessor exceeds its bufferView";
        return false;
    }
    output.reserve(output.size() + accessor.count);
    for (std::size_t index = 0; index < accessor.count; ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "model preview cancelled";
            return false;
        }
        std::size_t offset = 0;
        if (!safe_mul(index, stride, offset) || !safe_add(base, offset, offset)) {
            error = "glTF NORMAL offset overflows";
            return false;
        }
        const math::Vec3 normal{read_f32_le(buffer.data() + offset),
                                read_f32_le(buffer.data() + offset + 4),
                                read_f32_le(buffer.data() + offset + 8)};
        if (!math::IsFinite(normal.x) || !math::IsFinite(normal.y) || !math::IsFinite(normal.z) ||
            math::LengthSquared(normal) <= math::Epsilon) {
            error = "glTF NORMAL contains an invalid vector";
            return false;
        }
        output.push_back(math::Normalize(normal));
    }
    return true;
}

bool read_index_accessor(const AccessorDesc &accessor, const BufferViewDesc &view,
                         const std::vector<std::vector<std::uint8_t>> &buffers,
                         const std::atomic_bool *cancel, std::size_t vertexCount,
                         std::vector<std::uint32_t> &output, std::string &error) {
    if (accessor.type != "SCALAR" || accessor.count == 0 || accessor.count > kMaxVertices * 3u ||
        view.buffer >= buffers.size() ||
        (accessor.componentType != 5121u && accessor.componentType != 5123u &&
         accessor.componentType != 5125u)) {
        error = "glTF index accessor is not a supported scalar";
        return false;
    }
    const std::size_t componentSize = accessor.componentType == 5121u   ? 1u
                                      : accessor.componentType == 5123u ? 2u
                                                                        : 4u;
    const auto stride = view.byteStride == 0 ? componentSize : view.byteStride;
    if (stride < componentSize) {
        error = "glTF index byteStride is too small";
        return false;
    }
    const auto &buffer = buffers[view.buffer];
    std::size_t base = 0, span = 0;
    if (!safe_add(view.byteOffset, accessor.byteOffset, base) ||
        !safe_mul(accessor.count - 1u, stride, span) || !safe_add(span, componentSize, span) ||
        !in_range(base, span, buffer.size()) ||
        !in_range(view.byteOffset, view.byteLength, buffer.size()) || base < view.byteOffset ||
        !in_range(base - view.byteOffset, span, view.byteLength)) {
        error = "glTF index accessor exceeds its bufferView";
        return false;
    }
    output.reserve(output.size() + accessor.count);
    for (std::size_t index = 0; index < accessor.count; ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "model preview cancelled";
            return false;
        }
        std::size_t offset = 0;
        if (!safe_mul(index, stride, offset) || !safe_add(base, offset, offset)) {
            error = "glTF index offset overflows";
            return false;
        }
        std::uint32_t value = 0;
        if (componentSize == 1u)
            value = buffer[offset];
        else if (componentSize == 2u)
            value = static_cast<std::uint32_t>(buffer[offset]) |
                    (static_cast<std::uint32_t>(buffer[offset + 1]) << 8u);
        else
            value = read_u32_le(buffer.data() + offset);
        if (value >= vertexCount) {
            error = "glTF index points outside POSITION";
            return false;
        }
        output.push_back(value);
    }
    return true;
}

float read_animation_component(const std::uint8_t *bytes, std::uint32_t type) noexcept {
    if (type == 5126u)
        return read_f32_le(bytes);
    // Decode signed BYTE/SHORT explicitly, including their asymmetric minimum.
    const bool wide = type == 5122u || type == 5123u;
    const std::int32_t raw =
        bytes[0] | (wide ? static_cast<std::int32_t>(bytes[1]) << 8 : 0);
    const std::int32_t sign = wide ? 32768 : 128;
    if (type == 5121u || type == 5123u)
        return static_cast<float>(raw) / static_cast<float>(2 * sign - 1);
    const auto value = raw >= sign ? raw - 2 * sign : raw;
    return std::max(-1.0f, static_cast<float>(value) / static_cast<float>(sign - 1));
}

struct JointRange {
    std::size_t first{}, count{};
};

struct MeshInstance {
    std::size_t mesh{};
    animation::BoneIndex bone{animation::InvalidBone};
    JointRange skin{}, morph{};
};

struct SkinReader {
    const std::vector<AccessorDesc> &accessors;
    const std::vector<BufferViewDesc> &views;
    const std::vector<std::vector<std::uint8_t>> &buffers;
    const std::atomic_bool *cancel;

    const AccessorDesc *lookup(const JsonValue *index) const {
        std::size_t i;
        return !accessors.empty() && number_to_size(index, accessors.size() - 1, i)
                   ? &accessors[i] : nullptr;
    }

    const std::uint8_t *data(const AccessorDesc &a, std::size_t bytes, std::size_t &stride) const {
        const auto &view = views[a.bufferView];
        stride = view.byteStride ? view.byteStride : bytes;
        std::size_t span = 0;
        if (!a.count || stride < bytes || !safe_mul(a.count - 1, stride, span) ||
            !safe_add(span, bytes, span) || !in_range(a.byteOffset, span, view.byteLength))
            return nullptr;
        // Each complete view was range-checked against its buffer when parsing the table.
        return buffers[view.buffer].data() + view.byteOffset + a.byteOffset;
    }

    bool read_joints(const JsonValue &skin, const std::vector<EditorModelNodePreview> &nodes,
                     std::vector<animation::SkinJoint> &output, JointRange &range) const {
        const auto *list = member(skin, "joints");
        if (nodes.empty() || !list || list->kind() != JsonValue::Kind::Array ||
            list->array_items().empty() || list->array_items().size() > nodes.size() ||
            output.size() + list->array_items().size() > animation::InvalidBone)
            return false;
        range = {output.size(), list->array_items().size()};
        const std::uint8_t *matrices = nullptr;
        std::size_t stride = 0;
        if (const auto *index = member(skin, "inverseBindMatrices")) {
            const auto *a = lookup(index);
            if (!a || a->type != "MAT4" || a->componentType != 5126u || a->normalized ||
                a->count < range.count || !(matrices = data(*a, 64, stride)))
                return false;
        }
        std::vector<bool> used(nodes.size());
        for (std::size_t i = 0; i < range.count; ++i) {
            std::size_t node;
            if (!number_to_size(&list->array_items()[i], nodes.size() - 1, node) || used[node])
                return false;
            used[node] = true;
            animation::SkinJoint joint;
            joint.bone = nodes[node].bone;
            if (matrices) {
                for (std::size_t k = 0; k < 16; ++k) {
                    const float v = read_f32_le(matrices + i * stride + k * 4);
                    // Basis conversion S * inverseBind * S, S = diag(1, 1, -1, 1).
                    joint.inverseBind.m[k] = ((k % 4 == 2) != (k / 4 == 2)) ? -v : v;
                }
            }
            output.push_back(joint);
        }
        return true;
    }

    bool read_weights(const JsonValue &attributes, JointRange range, std::size_t offset,
                      std::size_t count, std::vector<animation::SkinWeights> &output) const {
        if (member(attributes, "JOINTS_2") || member(attributes, "WEIGHTS_2"))
            return false;
        for (std::size_t set = 0; set < 2; ++set) {
            const auto *ji = member(attributes, set ? "JOINTS_1" : "JOINTS_0");
            const auto *wi = member(attributes, set ? "WEIGHTS_1" : "WEIGHTS_0");
            if (set && !ji && !wi)
                break;
            const auto *j = lookup(ji);
            const auto *w = lookup(wi);
            if (!j || !w || j->count != count || w->count != count || j->type != "VEC4" ||
                w->type != "VEC4" || j->normalized ||
                (j->componentType != 5121 && j->componentType != 5123) ||
                !(w->componentType == 5126 ? !w->normalized :
                  w->normalized && (w->componentType == 5121 || w->componentType == 5123)))
                return false;
            const auto jBytes = j->componentType == 5121 ? 1u : 2u;
            const auto wBytes = w->componentType == 5126 ? 4u : w->componentType == 5121 ? 1u : 2u;
            std::size_t jStride, wStride;
            const auto *indices = data(*j, jBytes * 4, jStride);
            const auto *weights = data(*w, wBytes * 4, wStride);
            if (!indices || !weights)
                return false;
            for (std::size_t i = 0; i < count; ++i) {
                if (cancel && cancel->load(std::memory_order_relaxed))
                    return false;
                auto &v = output[offset + i];
                for (std::size_t k = 0; k < 4; ++k) {
                    const auto *p = indices + i * jStride + k * jBytes;
                    const std::size_t index = p[0] | (jBytes == 2 ? p[1] << 8 : 0);
                    if (index >= range.count)
                        return false;
                    v.joints[v.count] = static_cast<animation::BoneIndex>(range.first + index);
                    v.weights[v.count++] = read_animation_component(
                        weights + i * wStride + k * wBytes, w->componentType);
                }
            }
        }
        return true;
    }
};

bool read_float_accessor(const AccessorDesc &accessor, const BufferViewDesc &view,
                         const std::vector<std::vector<std::uint8_t>> &buffers,
                         const std::atomic_bool *cancel, std::size_t components,
                         std::vector<float> &output, std::string &error, bool weights = false) {
    const auto elementLimit = weights ? kMaxVertices * 3 : components == 1u ? kMaxAnimationKeys
                                                                            : 3u * kMaxAnimationKeys;
    const auto type = accessor.componentType;
    const bool floatData = type == 5126u && !accessor.normalized;
    const bool packed =
        (components == 4u || weights) && accessor.normalized && type >= 5120u && type <= 5123u;
    if ((!floatData && !packed) || accessor.count == 0 ||
        accessor.count > elementLimit || view.buffer >= buffers.size() ||
        (accessor.type == "SCALAR" && components != 1u) ||
        (accessor.type == "VEC3" && components != 3u) ||
        (accessor.type == "VEC4" && components != 4u) ||
        (accessor.type != "SCALAR" && accessor.type != "VEC3" && accessor.type != "VEC4")) {
        error = "glTF animation accessor has an unsupported component type or shape";
        return false;
    }
    const std::size_t componentBytes = floatData ? sizeof(float) : (type <= 5121u ? 1u : 2u);
    const std::size_t elementBytes = components * componentBytes;
    const auto stride = view.byteStride == 0 ? elementBytes : view.byteStride;
    if (stride < elementBytes) {
        error = "glTF animation byteStride is too small";
        return false;
    }
    const auto &buffer = buffers[view.buffer];
    std::size_t base = 0, span = 0;
    if (!safe_add(view.byteOffset, accessor.byteOffset, base) ||
        !safe_mul(accessor.count - 1u, stride, span) || !safe_add(span, elementBytes, span) ||
        !in_range(base, span, buffer.size()) ||
        !in_range(view.byteOffset, view.byteLength, buffer.size()) || base < view.byteOffset ||
        !in_range(base - view.byteOffset, span, view.byteLength)) {
        error = "glTF animation accessor exceeds its bufferView";
        return false;
    }
    std::size_t outputCount = 0;
    if (!safe_mul(accessor.count, components, outputCount) ||
        outputCount > elementLimit * 4u) {
        error = "glTF animation accessor exceeds the preview key limit";
        return false;
    }
    output.reserve(output.size() + outputCount);
    for (std::size_t index = 0; index < accessor.count; ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "model preview cancelled";
            return false;
        }
        std::size_t offset = 0;
        if (!safe_mul(index, stride, offset) || !safe_add(base, offset, offset)) {
            error = "glTF animation accessor offset overflows";
            return false;
        }
        for (std::size_t component = 0; component < components; ++component) {
            const auto value =
                read_animation_component(buffer.data() + offset + component * componentBytes, type);
            if (!std::isfinite(value)) {
                error = "glTF animation accessor contains a non-finite value";
                return false;
            }
            output.push_back(value);
        }
    }
    return true;
}

template <class Key, class Convert>
bool decode_animation_keys(const std::vector<float> &times, const std::vector<float> &values,
                           animation::Interpolation mode, std::vector<Key> &keys,
                           std::vector<animation::Tangents<typename Key::value_type>> &tangents,
                           Convert convert, std::string &error) {
    constexpr bool rotation = std::is_same_v<Key, animation::QuatKey>;
    constexpr std::size_t components = rotation ? 4u : 3u;
    const bool cubic = mode == animation::Interpolation::CubicSpline;
    if (!keys.empty()) {
        error = "glTF animation contains duplicate channels for one node and path";
        return false;
    }
    keys.reserve(times.size());
    if (cubic)
        tangents.reserve(times.size());
    for (std::size_t i = 0; i < times.size(); ++i) {
        // Cubic output consists of [in tangent, value, out tangent] triples.
        // Derivatives follow the same basis change, but must retain magnitude.
        const auto *value = values.data() + (cubic ? 3u * i + 1u : i) * components;
        auto converted = convert(value);
        if constexpr (rotation) {
            const auto norm2 = math::LengthSquared(converted);
            if (!std::isfinite(norm2) || norm2 <= math::Epsilon * math::Epsilon) {
                error = "glTF animation contains a degenerate rotation key";
                return false;
            }
            converted = math::Normalize(converted);
        }
        keys.push_back({times[i], converted});
        if (cubic)
            tangents.push_back({convert(value - components), convert(value + components)});
    }
    return true;
}

bool decode_animation_channel(animation::BoneTrack &track, std::string_view path,
                              animation::Interpolation mode, const std::vector<float> &times,
                              const std::vector<float> &values, std::string &error) {
    if (path == "rotation") {
        track.rotationInterpolation = mode;
        return decode_animation_keys(
            times, values, mode, track.rotations, track.rotationTangents,
            [](const float *v) { return math::Quat{-v[0], -v[1], v[2], v[3]}; }, error);
    }
    if (path == "translation") {
        track.positionInterpolation = mode;
        return decode_animation_keys(
            times, values, mode, track.positions, track.positionTangents,
            [](const float *v) { return math::Vec3{v[0], v[1], -v[2]}; }, error);
    }
    track.scaleInterpolation = mode;
    return decode_animation_keys(
        times, values, mode, track.scales, track.scaleTangents,
        [](const float *v) { return math::Vec3{v[0], v[1], v[2]}; }, error);
}

bool parse_float_array(const JsonValue *value, std::size_t count, float minimum, float maximum,
                       float *output, std::string &error, std::string_view label) {
    if (!value || value->kind() != JsonValue::Kind::Array || value->array_items().size() != count) {
        error = "glTF " + std::string(label) + " must contain " + std::to_string(count) + " values";
        return false;
    }
    for (std::size_t index = 0; index < count; ++index) {
        if (!number_to_float(&value->array_items()[index], minimum, maximum, output[index])) {
            error = "glTF " + std::string(label) + " contains an invalid value";
            return false;
        }
    }
    return true;
}

std::uint64_t revision(std::string_view path, std::uint64_t stamp, std::size_t vertices,
                       std::size_t triangles, std::string_view format) noexcept {
    return preview_revision(path, format, stamp, vertices, triangles);
}

void calculate_bounds_and_wire(const Geometry &geometry, EditorModelPreviewSnapshot &snapshot,
                               const std::atomic_bool *cancel) {
    math::Vec3 minimum{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                       std::numeric_limits<float>::max()};
    math::Vec3 maximum{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                       std::numeric_limits<float>::lowest()};
    for (const auto &point : geometry.vertices) {
        minimum.x = std::min(minimum.x, point.x);
        minimum.y = std::min(minimum.y, point.y);
        minimum.z = std::min(minimum.z, point.z);
        maximum.x = std::max(maximum.x, point.x);
        maximum.y = std::max(maximum.y, point.y);
        maximum.z = std::max(maximum.z, point.z);
    }
    snapshot.minX = minimum.x;
    snapshot.minY = minimum.y;
    snapshot.minZ = minimum.z;
    snapshot.maxX = maximum.x;
    snapshot.maxY = maximum.y;
    snapshot.maxZ = maximum.z;
    const math::Vec3 extent = maximum - minimum;
    int horizontal = 0, vertical = 1;
    if (extent.z > extent.x && extent.z >= extent.y)
        horizontal = 2;
    if ((horizontal == 0 && extent.z > extent.y) || (horizontal == 2 && extent.x > extent.y))
        vertical = 1;
    else if (horizontal == 0)
        vertical = 2;
    else
        vertical = 0;
    const auto coordinate = [](const math::Vec3 &point, int axis) {
        return axis == 0 ? point.x : axis == 1 ? point.y : point.z;
    };
    const float minHorizontal = coordinate(minimum, horizontal);
    const float minVertical = coordinate(minimum, vertical);
    const float horizontalExtent =
        std::max(1.0e-6f, coordinate(maximum, horizontal) - minHorizontal);
    const float verticalExtent = std::max(1.0e-6f, coordinate(maximum, vertical) - minVertical);
    auto wire = std::make_shared<std::vector<ui::Vec2>>();
    wire->reserve(std::min<std::size_t>(geometry.indices.size() * 2u, kMaxWireSegments * 2u));
    const auto project = [&](std::uint32_t index) {
        const auto &point = geometry.vertices[index];
        return ui::Vec2{(coordinate(point, horizontal) - minHorizontal) / horizontalExtent,
                        1.0f - (coordinate(point, vertical) - minVertical) / verticalExtent};
    };
    for (std::size_t index = 0;
         index + 2 < geometry.indices.size() && wire->size() < kMaxWireSegments * 2u; index += 3) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return;
        const auto a = project(geometry.indices[index]);
        const auto b = project(geometry.indices[index + 1]);
        const auto c = project(geometry.indices[index + 2]);
        wire->push_back(a);
        wire->push_back(b);
        wire->push_back(b);
        wire->push_back(c);
        wire->push_back(c);
        wire->push_back(a);
    }
    snapshot.wireSegments = std::move(wire);
}

EditorModelPreviewResult failed(std::string path, std::uint64_t generation,
                                std::uint64_t sourceStamp, std::string error) {
    EditorModelPreviewResult result;
    result.generation = generation;
    result.sourceStamp = sourceStamp;
    result.path = std::move(path);
    result.error = std::move(error);
    return result;
}

} // namespace

static EditorModelPreviewResult
load_editor_gltf_preview_source(const FileSystemService &files, std::string path,
                                const std::vector<std::uint8_t> &source, std::uint64_t generation,
                                std::uint64_t sourceStamp, const std::atomic_bool *cancel) {
    if (cancel && cancel->load(std::memory_order_relaxed))
        return failed(path, generation, sourceStamp, "model preview cancelled");

    std::string error;
    auto extension = std::filesystem::path(path).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    const bool vrm = extension == ".vrm";
    const bool vrma = extension == ".vrma";
    const bool binary = extension == ".glb" || vrm || vrma;
    std::string json;
    std::vector<std::uint8_t> embeddedBinary;
    if (binary) {
        if (!parse_glb(source, json, embeddedBinary, error))
            return failed(path, generation, sourceStamp, error);
    } else {
        json.assign(reinterpret_cast<const char *>(source.data()), source.size());
        if (json.size() >= 3 && static_cast<unsigned char>(json[0]) == 0xefu &&
            static_cast<unsigned char>(json[1]) == 0xbbu &&
            static_cast<unsigned char>(json[2]) == 0xbfu)
            json.erase(0, 3);
    }
    JsonValue root;
    if (!JsonParser(json, data::JsonLimits{kMaxSourceBytes, kMaxJsonDepth, 2000000, kMaxStringBytes, kMaxJsonArrayEntries, kMaxJsonObjectEntries}).parse(root, error) || root.kind() != JsonValue::Kind::Object)
        return failed(path, generation, sourceStamp,
                      error.empty() ? "glTF JSON root is not an object" : error);

    const auto *buffersValue = member(root, "buffers");
    const auto *viewsValue = member(root, "bufferViews");
    const auto *accessorsValue = member(root, "accessors");
    const auto *meshesValue = member(root, "meshes");
    if (!buffersValue || buffersValue->kind() != JsonValue::Kind::Array || !viewsValue ||
        viewsValue->kind() != JsonValue::Kind::Array || !accessorsValue ||
        accessorsValue->kind() != JsonValue::Kind::Array ||
        (meshesValue && meshesValue->kind() != JsonValue::Kind::Array) ||
        (!meshesValue && !member(root, "animations")))
        return failed(path, generation, sourceStamp,
                      "glTF is missing buffers, accessors, bufferViews or meshes");
    const auto meshCount = meshesValue ? meshesValue->array_items().size() : 0u;
    if (buffersValue->array_items().size() > 256 ||
        viewsValue->array_items().size() > kMaxJsonArrayEntries ||
        accessorsValue->array_items().size() > kMaxJsonArrayEntries || meshCount > 4096)
        return failed(path, generation, sourceStamp, "glTF table exceeds the preview limit");

    std::vector<std::vector<std::uint8_t>> buffers;
    buffers.reserve(buffersValue->array_items().size());
    const auto modelRelative = std::filesystem::path(path);
    std::size_t totalBufferBytes = 0;
    for (std::size_t index = 0; index < buffersValue->array_items().size(); ++index) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return failed(path, generation, sourceStamp, "model preview cancelled");
        const auto &value = buffersValue->array_items()[index];
        std::size_t declaredLength = 0;
        if (value.kind() != JsonValue::Kind::Object ||
            !number_to_size(member(value, "byteLength"), kMaxBufferBytes, declaredLength))
            return failed(path, generation, sourceStamp, "glTF buffer has an invalid byteLength");
        std::string uri;
        const auto *uriValue = member(value, "uri");
        if (uriValue && !string_value(uriValue, uri))
            return failed(path, generation, sourceStamp, "glTF buffer URI is invalid");
        std::vector<std::uint8_t> loaded;
        if (!load_buffer(files, modelRelative, uri,
                         binary && index == 0 ? &embeddedBinary : nullptr, loaded, error))
            return failed(path, generation, sourceStamp, error);
        if (loaded.size() < declaredLength)
            return failed(path, generation, sourceStamp, "glTF buffer is shorter than byteLength");
        loaded.resize(declaredLength);
        if (!safe_add(totalBufferBytes, loaded.size(), totalBufferBytes) ||
            totalBufferBytes > kMaxBufferBytes)
            return failed(path, generation, sourceStamp,
                          "glTF buffers exceed the aggregate preview limit");
        buffers.push_back(std::move(loaded));
    }

    std::vector<BufferViewDesc> views;
    views.reserve(viewsValue->array_items().size());
    for (const auto &value : viewsValue->array_items()) {
        BufferViewDesc view;
        if (!parse_buffer_view(value, view, error) || view.buffer >= buffers.size() ||
            !in_range(view.byteOffset, view.byteLength, buffers[view.buffer].size()))
            return failed(path, generation, sourceStamp,
                          error.empty() ? "glTF bufferView exceeds its buffer" : error);
        views.push_back(view);
    }
    std::vector<AccessorDesc> accessors;
    accessors.reserve(accessorsValue->array_items().size());
    for (const auto &value : accessorsValue->array_items()) {
        AccessorDesc accessor;
        if (!parse_accessor(value, accessor, error) || accessor.bufferView >= views.size())
            return failed(path, generation, sourceStamp,
                          error.empty() ? "glTF accessor references an invalid bufferView" : error);
        accessors.push_back(std::move(accessor));
    }

    std::vector<EditorModelNodePreview> nodeMetadata;
    std::vector<math::Transform> nodeBindPose;
    // Keep the original mesh order (including unreferenced assets), appending
    // additional instances in node order. Their skins and morph curves can differ.
    std::vector<MeshInstance> instances(meshCount);
    std::vector<std::size_t> instanceCounts(instances.size(), 1);
    std::vector<std::size_t> nodeInstances;
    for (std::size_t i = 0; i < instances.size(); ++i)
        instances[i].mesh = i;
    std::vector<animation::SkinJoint> skinJoints;
    std::vector<animation::SkinWeights> skinWeights;
    const SkinReader skinReader{accessors, views, buffers, cancel};
    std::shared_ptr<animation::Skeleton> animationSkeleton;
    if (const auto *nodesValue = member(root, "nodes")) {
        if (nodesValue->kind() != JsonValue::Kind::Array ||
            nodesValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF node table exceeds the preview limit");
        nodeMetadata.resize(nodesValue->array_items().size());
        nodeBindPose.resize(nodesValue->array_items().size());
        for (std::size_t index = 0; index < nodesValue->array_items().size(); ++index) {
            const auto &value = nodesValue->array_items()[index];
            if (value.kind() != JsonValue::Kind::Object)
                return failed(path, generation, sourceStamp, "glTF node is not an object");
            auto &node = nodeMetadata[index];
            if (!optional_string(value, "name", node.name, error) ||
                !optional_index(value, "mesh", meshCount == 0 ? 0 : meshCount - 1u, node.mesh,
                                error))
                return failed(path, generation, sourceStamp, error);
            if (node.name.empty())
                node.name = "Node #" + std::to_string(index + 1u);
            const bool hasMatrix = member(value, "matrix") != nullptr;
            const bool hasTranslation = member(value, "translation") != nullptr;
            const bool hasRotation = member(value, "rotation") != nullptr;
            const bool hasScale = member(value, "scale") != nullptr;
            if (hasMatrix && (hasTranslation || hasRotation || hasScale))
                return failed(path, generation, sourceStamp,
                              "glTF node cannot combine matrix and TRS transforms");
            auto &bind = nodeBindPose[index];
            if (hasMatrix) {
                const auto *matrix = member(value, "matrix");
                if (!matrix || matrix->kind() != JsonValue::Kind::Array ||
                    matrix->array_items().size() != 16u)
                    return failed(path, generation, sourceStamp, "glTF node matrix is invalid");
                math::Mat4 matrixValue = math::Mat4::Identity();
                for (std::size_t component = 0; component < 16u; ++component) {
                    if (!number_to_float(&matrix->array_items()[component], -1.0e6f, 1.0e6f,
                                         matrixValue.m[component]))
                        return failed(path, generation, sourceStamp,
                                      "glTF node matrix contains an invalid value");
                }
                if (!math::Decompose(matrixValue, bind))
                    return failed(path, generation, sourceStamp,
                                  "glTF node matrix cannot be decomposed for preview");
            } else {
                float values[4]{};
                if (hasTranslation) {
                    if (!parse_float_array(member(value, "translation"), 3u, -1.0e6f, 1.0e6f,
                                           values, error, "node translation"))
                        return failed(path, generation, sourceStamp, error);
                    bind.position = {values[0], values[1], values[2]};
                }
                if (hasRotation) {
                    if (!parse_float_array(member(value, "rotation"), 4u, -1.0f, 1.0f, values,
                                           error, "node rotation"))
                        return failed(path, generation, sourceStamp, error);
                    bind.rotation =
                        math::Normalize(math::Quat{values[0], values[1], values[2], values[3]});
                }
                if (hasScale) {
                    if (!parse_float_array(member(value, "scale"), 3u, -1.0e4f, 1.0e4f, values,
                                           error, "node scale"))
                        return failed(path, generation, sourceStamp, error);
                    bind.scale = {values[0], values[1], values[2]};
                }
            }
            // glTF defines right-handed coordinates. Change basis with
            // S=diag(1,1,-1): M_engine=S*M_gltf*S, including animation poses.
            bind.position.z = -bind.position.z;
            bind.rotation.x = -bind.rotation.x;
            bind.rotation.y = -bind.rotation.y;
        }
        for (std::size_t index = 0; index < nodesValue->array_items().size(); ++index) {
            const auto *children = member(nodesValue->array_items()[index], "children");
            if (!children)
                continue;
            if (children->kind() != JsonValue::Kind::Array ||
                children->array_items().size() > kMaxModelMetadataEntries)
                return failed(path, generation, sourceStamp, "glTF node children list is invalid");
            for (const auto &child : children->array_items()) {
                std::size_t childIndex = 0;
                if (!number_to_size(&child, nodeMetadata.size() == 0 ? 0 : nodeMetadata.size() - 1u,
                                    childIndex) ||
                    childIndex == index)
                    return failed(path, generation, sourceStamp,
                                  "glTF node child index is invalid");
                auto &childNode = nodeMetadata[childIndex];
                if (childNode.parent >= 0 && childNode.parent != static_cast<std::int32_t>(index))
                    return failed(path, generation, sourceStamp, "glTF node has multiple parents");
                childNode.parent = static_cast<std::int32_t>(index);
            }
        }
        std::vector<std::uint8_t> visitState(nodeMetadata.size(), 0);
        std::vector<std::size_t> order;
        order.reserve(nodeMetadata.size());
        // Walk parent links iteratively, preserving node order without using the call stack.
        for (std::size_t index = 0; index < nodeMetadata.size(); ++index) {
            if (visitState[index] == 2)
                continue;
            const auto first = order.size();
            for (auto i = index; visitState[i] != 2;) {
                if (visitState[i] == 1)
                    return failed(path, generation, sourceStamp, "glTF node hierarchy contains a cycle");
                visitState[i] = 1;
                order.push_back(i);
                const auto parent = nodeMetadata[i].parent;
                if (parent < 0)
                    break;
                i = static_cast<std::size_t>(parent);
            }
            std::reverse(order.begin() + static_cast<std::ptrdiff_t>(first), order.end());
            for (auto k = first; k < order.size(); ++k)
                visitState[order[k]] = 2;
        }
        animationSkeleton = std::make_shared<animation::Skeleton>();
        std::vector<animation::BoneIndex> nodeBones(nodeMetadata.size(), animation::InvalidBone);
        for (const auto nodeIndex : order) {
            const auto boneIndex =
                static_cast<animation::BoneIndex>(animationSkeleton->parents.size());
            nodeBones[nodeIndex] = boneIndex;
            nodeMetadata[nodeIndex].bone = boneIndex;
            const auto parent = nodeMetadata[nodeIndex].parent;
            animationSkeleton->parents.push_back(
                parent < 0 ? animation::InvalidBone : nodeBones[static_cast<std::size_t>(parent)]);
            animationSkeleton->bindPose.push_back(nodeBindPose[nodeIndex]);
            animationSkeleton->inverseBindMatrices.push_back(math::Mat4::Identity());
            animationSkeleton->names.push_back(nodeMetadata[nodeIndex].name);
        }
        if (!animationSkeleton->valid())
            return failed(path, generation, sourceStamp,
                          "glTF node hierarchy is not a valid preview skeleton");
        const auto *skins = member(root, "skins");
        std::vector<JointRange> ranges;
        if (skins) {
            if (skins->kind() != JsonValue::Kind::Array ||
                skins->array_items().size() > kMaxModelMetadataEntries)
                return failed(path, generation, sourceStamp, "glTF skin table is invalid");
            ranges.resize(skins->array_items().size());
        }
        nodeInstances.resize(nodeMetadata.size());
        for (std::size_t i = 0; i < nodeMetadata.size(); ++i) {
            const auto &node = nodeMetadata[i];
            if (node.mesh < 0)
                continue;
            const auto mesh = static_cast<std::size_t>(node.mesh);
            if (mesh >= instanceCounts.size())
                return failed(path, generation, sourceStamp, "glTF node mesh index is invalid");
            if (instances[mesh].bone == animation::InvalidBone) {
                nodeInstances[i] = mesh;
            } else {
                if (instances.size() >= kMaxModelMetadataEntries)
                    return failed(path, generation, sourceStamp,
                                  "glTF mesh instances exceed the preview limit");
                nodeInstances[i] = instances.size();
                instances.push_back({mesh});
                ++instanceCounts[mesh];
            }
            auto &instance = instances[nodeInstances[i]];
            instance.bone = node.bone;
            if (const auto *index = member(nodesValue->array_items()[i], "skin")) {
                std::size_t skin;
                if (ranges.empty() || !number_to_size(index, ranges.size() - 1, skin))
                    return failed(path, generation, sourceStamp, "glTF skin index is invalid");
                auto &range = ranges[skin];
                if (!range.count && !skinReader.read_joints(skins->array_items()[skin],
                                                             nodeMetadata, skinJoints, range))
                    return failed(path, generation, sourceStamp, "glTF skin joint table is invalid");
                instance.skin = range;
            }
        }
    }

    std::vector<EditorModelImagePreview> imageMetadata;
    std::vector<EditorModelTextureArtifact> imageArtifacts;
    std::size_t totalImageArtifactBytes = 0;
    if (const auto *imagesValue = member(root, "images")) {
        if (imagesValue->kind() != JsonValue::Kind::Array ||
            imagesValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF image table exceeds the preview limit");
        imageMetadata.reserve(imagesValue->array_items().size());
        imageArtifacts.reserve(imagesValue->array_items().size());
        for (const auto &value : imagesValue->array_items()) {
            if (!parse_image_metadata(value, imageMetadata, error))
                return failed(path, generation, sourceStamp, error);
            const auto &image = imageMetadata.back();
            if (image.bufferView >= 0 && static_cast<std::size_t>(image.bufferView) >= views.size())
                return failed(path, generation, sourceStamp,
                              "glTF image bufferView is outside the bufferView table");
            std::vector<std::uint8_t> encoded;
            if (!load_image_artifact(files, modelRelative, image, views, buffers, encoded, error))
                return failed(path, generation, sourceStamp, error);
            if (!safe_add(totalImageArtifactBytes, encoded.size(), totalImageArtifactBytes) ||
                totalImageArtifactBytes > kMaxImageArtifactTotalBytes)
                return failed(path, generation, sourceStamp,
                              "glTF image artifacts exceed the aggregate preview limit");
            EditorModelTextureArtifact artifact;
            artifact.imageIndex = static_cast<std::int32_t>(imageMetadata.size() - 1u);
            artifact.uri = image.uri;
            artifact.mimeType = image.mimeType;
            artifact.encodedBytes =
                std::make_shared<const std::vector<std::uint8_t>>(std::move(encoded));
            imageArtifacts.push_back(std::move(artifact));
        }
    }

    std::vector<EditorModelTexturePreview> textureMetadata;
    std::size_t samplerCount = 0;
    if (const auto *samplersValue = member(root, "samplers")) {
        if (samplersValue->kind() != JsonValue::Kind::Array ||
            samplersValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF sampler table exceeds the preview limit");
        samplerCount = samplersValue->array_items().size();
    }
    if (const auto *texturesValue = member(root, "textures")) {
        if (texturesValue->kind() != JsonValue::Kind::Array ||
            texturesValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF texture table exceeds the preview limit");
        textureMetadata.reserve(texturesValue->array_items().size());
        for (const auto &value : texturesValue->array_items()) {
            if (!parse_texture_metadata(value, imageMetadata.size(), samplerCount, textureMetadata,
                                        error))
                return failed(path, generation, sourceStamp, error);
        }
    }

    std::vector<EditorModelMaterialPreview> materialMetadata;
    if (const auto *materialsValue = member(root, "materials")) {
        if (materialsValue->kind() != JsonValue::Kind::Array ||
            materialsValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF material table exceeds the preview limit");
        materialMetadata.reserve(materialsValue->array_items().size());
        for (const auto &value : materialsValue->array_items()) {
            if (!parse_material_metadata(value, textureMetadata.size(), materialMetadata, error))
                return failed(path, generation, sourceStamp, error);
        }
    }

    auto morphs = std::make_shared<EditorModelMorphs>();
    std::size_t remainingAnimationBytes = kMaxAnimationBytes;
    for (auto &instance : instances) {
        const auto &source = meshesValue->array_items()[instance.mesh];
        const auto *primitives = member(source, "primitives");
        if (!primitives || primitives->kind() != JsonValue::Kind::Array || primitives->array_items().empty())
            continue;
        const auto *targets = member(primitives->array_items().front(), "targets");
        if (!targets)
            continue;
        const auto first = morphs->defaultWeights.size();
        if (targets->kind() != JsonValue::Kind::Array || targets->array_items().empty() ||
            targets->array_items().size() > kMaxModelMetadataEntries - first)
            return failed(path, generation, sourceStamp, "glTF morph table exceeds preview limit");
        const auto count = targets->array_items().size();
        instance.morph = {first, count};
        morphs->defaultWeights.resize(first + count);
        if (const auto *weights = member(source, "weights")) {
            if (!parse_float_array(weights, count, -1e6f, 1e6f,
                                   morphs->defaultWeights.data() + first, error, "mesh weights"))
                return failed(path, generation, sourceStamp, error);
        }
    }
    for (std::size_t i = 0; i < nodeMetadata.size(); ++i) {
        const auto &node = nodeMetadata[i];
        if (node.mesh < 0)
            continue;
        const auto range = instances[nodeInstances[i]].morph;
        if (!range.count)
            continue;
        const auto *weights = member(member(root, "nodes")->array_items()[i], "weights");
        if (weights && !parse_float_array(weights, range.count, -1e6f, 1e6f,
                                          morphs->defaultWeights.data() + range.first, error,
                                          "node weights"))
            return failed(path, generation, sourceStamp, error);
    }

    // Static VRM meshes often repeat all face shapes for every material.
    // Zero, undriven defaults need no dense per-vertex deltas for pose preview.
    const bool restMorphs =
        vrm && !member(root, "animations") &&
        std::all_of(morphs->defaultWeights.begin(), morphs->defaultWeights.end(),
                    [](float w) { return w == 0; });
    std::vector<EditorModelAnimationPreview> animationMetadata;
    if (const auto *animationsValue = member(root, "animations")) {
        if (animationsValue->kind() != JsonValue::Kind::Array ||
            animationsValue->array_items().size() > kMaxModelMetadataEntries)
            return failed(path, generation, sourceStamp,
                          "glTF animation table exceeds the preview limit");
        animationMetadata.reserve(animationsValue->array_items().size());
        std::size_t lastInputIndex = accessors.size();
        std::vector<float> times, values;
        for (std::size_t index = 0; index < animationsValue->array_items().size(); ++index) {
            const auto &value = animationsValue->array_items()[index];
            const auto *samplers = member(value, "samplers");
            const auto *channels = member(value, "channels");
            if (value.kind() != JsonValue::Kind::Object || !samplers ||
                samplers->kind() != JsonValue::Kind::Array || !channels ||
                channels->kind() != JsonValue::Kind::Array ||
                samplers->array_items().size() > kMaxModelMetadataEntries ||
                channels->array_items().size() > kMaxModelMetadataEntries)
                return failed(path, generation, sourceStamp,
                              "glTF animation has invalid sampler/channel tables");
            EditorModelAnimationPreview animation;
            if (!optional_string(value, "name", animation.name, error))
                return failed(path, generation, sourceStamp, error);
            if (animation.name.empty())
                animation.name = "Animation #" + std::to_string(index + 1u);
            animation.samplerCount = samplers->array_items().size();
            animation.channelCount = channels->array_items().size();
            bool fullySupported = !channels->array_items().empty() && animationSkeleton != nullptr;
            std::shared_ptr<animation::AnimationClip> clip;
            for (const auto &channel : channels->array_items()) {
                if (channel.kind() != JsonValue::Kind::Object)
                    return failed(path, generation, sourceStamp,
                                  "glTF animation channel is not an object");
                std::size_t samplerIndex = 0;
                if (animation.samplerCount == 0 ||
                    !number_to_size(member(channel, "sampler"), animation.samplerCount - 1u,
                                    samplerIndex))
                    return failed(path, generation, sourceStamp,
                                  "glTF animation channel sampler index is invalid");
                const auto &sampler = samplers->array_items()[samplerIndex];
                if (!member(sampler, "input") || !member(sampler, "output")) {
                    // Keep incomplete, metadata-only animation records readable.
                    fullySupported = false;
                    continue;
                }
                std::size_t inputIndex = 0;
                std::size_t outputIndex = 0;
                if (accessors.empty() ||
                    !number_to_size(member(sampler, "input"), accessors.size() - 1u, inputIndex) ||
                    !number_to_size(member(sampler, "output"), accessors.size() - 1u, outputIndex))
                    return failed(path, generation, sourceStamp,
                                  "glTF animation accessor index is invalid");
                std::string interpolation = "LINEAR";
                if (!optional_string(sampler, "interpolation", interpolation, error))
                    return failed(path, generation, sourceStamp, error);
                auto mode = animation::Interpolation::Linear;
                if (interpolation == "STEP")
                    mode = animation::Interpolation::Step;
                else if (interpolation == "CUBICSPLINE")
                    mode = animation::Interpolation::CubicSpline;
                else if (interpolation != "LINEAR") {
                    fullySupported = false;
                    continue;
                }
                const auto *target = member(channel, "target");
                std::size_t nodeIndex = 0;
                std::string targetPath;
                if (!target || nodeMetadata.empty() || !animationSkeleton ||
                    !number_to_size(member(*target, "node"), nodeMetadata.size() - 1u, nodeIndex) ||
                    nodeMetadata[nodeIndex].bone == animation::InvalidBone ||
                    !string_value(member(*target, "path"), targetPath)) {
                    fullySupported = false;
                    continue;
                }
                const bool weights = targetPath == "weights";
                const auto &node = nodeMetadata[nodeIndex];
                JointRange morphRange;
                if (weights && node.mesh >= 0)
                    morphRange = instances[nodeInstances[nodeIndex]].morph;
                if (!morphRange.count && targetPath != "translation" && targetPath != "rotation" &&
                    targetPath != "scale") {
                    fullySupported = false;
                    continue;
                }
                const auto &input = accessors[inputIndex];
                const auto &output = accessors[outputIndex];
                const bool cubic = mode == animation::Interpolation::CubicSpline;
                const bool rotation = targetPath == "rotation";
                if (input.count < (cubic ? 2u : 1u) || input.count > kMaxAnimationKeys ||
                    output.count != input.count * (cubic ? 3u : 1u) * (weights ? morphRange.count : 1))
                    return failed(path, generation, sourceStamp,
                                  "glTF animation key count does not match interpolation");
                if (!clip) {
                    const auto bones = animationSkeleton->bone_count();
                    if (bones > remainingAnimationBytes / sizeof(animation::BoneTrack))
                        return failed(path, generation, sourceStamp,
                                      "glTF animation tracks exceed the preview budget");
                    remainingAnimationBytes -= bones * sizeof(animation::BoneTrack);
                    clip = std::make_shared<animation::AnimationClip>(bones);
                    clip->set_name(animation.name);
                }
                std::size_t keyBytes =
                    rotation ? sizeof(animation::QuatKey) : sizeof(animation::Vec3Key);
                if (cubic)
                    keyBytes += rotation ? sizeof(animation::Tangents<math::Quat>)
                                         : sizeof(animation::Tangents<math::Vec3>);
                if (weights) {
                    keyBytes = sizeof(animation::FloatKey) + (cubic ? sizeof(animation::Tangents<float>) : 0);
                    const auto overhead = morphRange.count * (sizeof(animation::FloatCurve) + sizeof(std::size_t));
                    if (overhead > remainingAnimationBytes)
                        return failed(path, generation, sourceStamp, "glTF morph curves exceed preview budget");
                    remainingAnimationBytes -= overhead;
                    keyBytes *= morphRange.count;
                }
                if (input.count > remainingAnimationBytes / keyBytes)
                    return failed(path, generation, sourceStamp,
                                  "glTF animation keys exceed the preview budget");
                remainingAnimationBytes -= input.count * keyBytes;
                // Exporters commonly reference one time stream across all bones.
                if (inputIndex != lastInputIndex) {
                    times.clear();
                    if (!read_float_accessor(input, views[input.bufferView], buffers, cancel, 1u,
                                             times, error))
                        return failed(path, generation, sourceStamp, error);
                    float previous = -1.0f;
                    for (float time : times) {
                        if (time < 0.0f || time > kMaxAnimationDuration || time <= previous)
                            return failed(path, generation, sourceStamp,
                                          "glTF animation input times are invalid");
                        previous = time;
                    }
                    lastInputIndex = inputIndex;
                }
                animation.duration = std::max(animation.duration, times.back());
                auto &track = clip->track(nodeMetadata[nodeIndex].bone);
                values.clear();
                if (!read_float_accessor(output, views[output.bufferView], buffers, cancel,
                                         weights ? 1u : rotation ? 4u : 3u, values, error, weights))
                    return failed(path, generation, sourceStamp, error);
                if (weights) {
                    auto &slots = animation.morphSlots;
                    if (std::find(slots.begin(), slots.end(), morphRange.first) != slots.end())
                        return failed(path, generation, sourceStamp, "glTF duplicate morph channel");
                    const auto width = morphRange.count;
                    for (std::size_t j = 0; j < width; ++j) {
                        slots.push_back(morphRange.first + j);
                        auto &curve = clip->curves.emplace_back();
                        curve.name = "weights/" + std::to_string(nodeIndex) + "/" + std::to_string(j);
                        curve.interpolation = mode;
                        curve.keys.reserve(times.size());
                        if (cubic)
                            curve.tangents.reserve(times.size());
                        for (std::size_t k = 0; k < times.size(); ++k) {
                            const auto pos = (cubic ? k * 3 + 1 : k) * width + j;
                            curve.keys.push_back({times[k], values[pos]});
                            if (cubic)
                                curve.tangents.push_back({values[pos - width], values[pos + width]});
                        }
                    }
                } else if (!decode_animation_channel(track, targetPath, mode, times, values, error))
                    return failed(path, generation, sourceStamp, error);
                ++animation.playableChannelCount;
            }
            animation.cpuPlayable =
                fullySupported && animation.playableChannelCount == animation.channelCount;
            if (animation.cpuPlayable && clip) {
                clip->set_duration(animation.duration);
                if (clip->valid_for(*animationSkeleton)) {
                    clip->compact_constant_keys();
                    animation.cpuClip = std::move(clip);
                } else
                    animation.cpuPlayable = false;
            }
            animationMetadata.push_back(std::move(animation));
        }
    }

    Geometry geometry;
    std::size_t primitiveCount = 0;
    std::size_t remainingVertices = kMaxVertices, remainingIndices = kMaxTriangles * 3;
    for (std::size_t instanceIndex = 0; instanceIndex < instances.size(); ++instanceIndex) {
        const auto &instance = instances[instanceIndex];
        const auto &mesh = meshesValue->array_items()[instance.mesh];
        const auto *primitives = member(mesh, "primitives");
        if (!primitives || primitives->kind() != JsonValue::Kind::Array || primitives->array_items().empty())
            return failed(path, generation, sourceStamp, "glTF mesh has no primitives");
        for (const auto &primitive : primitives->array_items()) {
            ++primitiveCount;
            if (primitive.kind() != JsonValue::Kind::Object)
                return failed(path, generation, sourceStamp, "glTF primitive is not an object");
            std::size_t mode = 4;
            if (const auto *modeValue = member(primitive, "mode")) {
                if (!number_to_size(modeValue, 7, mode))
                    return failed(path, generation, sourceStamp, "glTF primitive mode is invalid");
            }
            if (mode != 4)
                return failed(path, generation, sourceStamp,
                              "glTF preview supports TRIANGLES primitives only");
            const auto *attributes = member(primitive, "attributes");
            const auto *positionIndex = attributes ? member(*attributes, "POSITION") : nullptr;
            std::size_t positionAccessorIndex = 0;
            if (!number_to_size(positionIndex, accessors.size() ? accessors.size() - 1 : 0,
                                positionAccessorIndex))
                return failed(path, generation, sourceStamp,
                              "glTF primitive has no POSITION accessor");
            if (positionAccessorIndex >= accessors.size())
                return failed(path, generation, sourceStamp,
                              "glTF POSITION accessor index is outside the accessor table");
            const auto &positionAccessor = accessors[positionAccessorIndex];
            const auto &positionView = views[positionAccessor.bufferView];
            const auto *indexValue = member(primitive, "indices");
            const auto *indexAccessor = indexValue ? skinReader.lookup(indexValue) : nullptr;
            if (indexValue && !indexAccessor)
                return failed(path, generation, sourceStamp, "glTF indices accessor is invalid");
            // Charge every copy on the first encounter, before decoding a
            // potentially large accessor or duplicating any per-instance data.
            const auto copies = instanceIndex == instance.mesh ? instanceCounts[instance.mesh] : 0u;
            if (copies) {
                const auto indexCount = indexAccessor ? indexAccessor->count : positionAccessor.count;
                if (positionAccessor.count > remainingVertices / copies ||
                    indexCount > remainingIndices / copies)
                    return failed(path, generation, sourceStamp,
                                  "glTF expanded geometry exceeds the preview limit");
                remainingVertices -= positionAccessor.count * copies;
                remainingIndices -= indexCount * copies;
            }
            const std::size_t vertexOffset = geometry.vertices.size();
            if (positionAccessor.count > kMaxVertices - vertexOffset)
                return failed(path, generation, sourceStamp,
                              "glTF vertex count exceeds the preview limit");
            if (!read_position_accessor(positionAccessor, positionView, buffers, cancel,
                                        geometry.vertices, error))
                return failed(path, generation, sourceStamp, error);
            const auto range = instance.skin;
            const auto *targets = member(primitive, "targets");
            const auto morph = instance.morph;
            if (targets ? targets->kind() != JsonValue::Kind::Array ||
                          targets->array_items().size() != morph.count : morph.count != 0)
                return failed(path, generation, sourceStamp, "glTF inconsistent morph target count");
            for (std::size_t j = 0; !restMorphs && j < morph.count; ++j) {
                const auto &sourceTarget = targets->array_items()[j];
                const auto *position = member(sourceTarget, "POSITION");
                const auto *normal = member(sourceTarget, "NORMAL");
                if (normal && !member(*attributes, "NORMAL"))
                    return failed(path, generation, sourceStamp, "glTF morph NORMAL requires base normals");
                if (!position && !normal)
                    continue;
                const auto arrays = (position ? 1u : 0u) + (normal ? 1u : 0u);
                const auto bytes = sizeof(EditorModelMorphs::Target) +
                                   arrays * positionAccessor.count * sizeof(math::Vec3);
                if (copies && bytes > remainingAnimationBytes / copies)
                    return failed(path, generation, sourceStamp, "glTF invalid or oversized morph target");
                remainingAnimationBytes -= bytes * copies;
                auto &target = morphs->targets.emplace_back();
                target.vertexOffset = vertexOffset;
                target.weight = morph.first + j;
                // Both attributes are unnormalized vectors. In particular a zero
                // NORMAL delta is valid, unlike a base normal of length zero.
                const auto readDeltas = [&](const JsonValue *index, std::vector<math::Vec3> &out) {
                    if (!index)
                        return true;
                    const auto *a = skinReader.lookup(index);
                    if (!a || a->count != positionAccessor.count) {
                        error = "glTF morph delta count must match POSITION";
                        return false;
                    }
                    if (!read_position_accessor(*a, views[a->bufferView], buffers, cancel, out, error))
                        return false;
                    for (auto &delta : out)
                        delta.z = -delta.z;
                    return true;
                };
                if (!readDeltas(position, target.positionDeltas) ||
                    !readDeltas(normal, target.normalDeltas))
                    return failed(path, generation, sourceStamp, error);
            }
            if (!skinJoints.empty()) {
                skinWeights.resize(geometry.vertices.size());
                if (range.count && !skinReader.read_weights(*attributes, range, vertexOffset,
                                                            positionAccessor.count, skinWeights))
                    return failed(path, generation, sourceStamp,
                                  "glTF skin has invalid or unsupported JOINTS/WEIGHTS");
            }
            geometry.vertexBones.insert(geometry.vertexBones.end(), positionAccessor.count,
                                        range.count ? animation::InvalidBone : instance.bone);
            std::vector<math::Vec2> localTextureCoordinates;
            const auto *textureCoordinateIndex =
                attributes ? member(*attributes, "TEXCOORD_0") : nullptr;
            if (textureCoordinateIndex) {
                std::size_t textureAccessorIndex = 0;
                if (!number_to_size(textureCoordinateIndex,
                                    accessors.size() ? accessors.size() - 1 : 0,
                                    textureAccessorIndex) ||
                    textureAccessorIndex >= accessors.size())
                    return failed(path, generation, sourceStamp,
                                  "glTF TEXCOORD_0 accessor index is invalid");
                const auto &textureAccessor = accessors[textureAccessorIndex];
                if (textureAccessor.count != positionAccessor.count ||
                    !read_texcoord_accessor(textureAccessor, views[textureAccessor.bufferView],
                                            buffers, cancel, localTextureCoordinates, error))
                    return failed(path, generation, sourceStamp,
                                  error.empty() ? "glTF TEXCOORD_0 count does not match POSITION"
                                                : error);
                geometry.hasTextureCoordinates = true;
            } else {
                localTextureCoordinates.resize(positionAccessor.count);
            }
            geometry.textureCoordinates.insert(geometry.textureCoordinates.end(),
                                               localTextureCoordinates.begin(),
                                               localTextureCoordinates.end());
            std::vector<math::Vec3> localNormals;
            const auto *normalIndex = attributes ? member(*attributes, "NORMAL") : nullptr;
            if (normalIndex) {
                std::size_t normalAccessorIndex = 0;
                if (!number_to_size(normalIndex, accessors.size() ? accessors.size() - 1 : 0,
                                    normalAccessorIndex) ||
                    normalAccessorIndex >= accessors.size())
                    return failed(path, generation, sourceStamp,
                                  "glTF NORMAL accessor index is invalid");
                const auto &normalAccessor = accessors[normalAccessorIndex];
                if (normalAccessor.count != positionAccessor.count ||
                    !read_normal_accessor(normalAccessor, views[normalAccessor.bufferView], buffers,
                                          cancel, localNormals, error))
                    return failed(path, generation, sourceStamp,
                                  error.empty() ? "glTF NORMAL count does not match POSITION"
                                                : error);
                geometry.hasNormals = true;
            } else {
                localNormals.resize(positionAccessor.count, {0.0f, 0.0f, 1.0f});
            }
            geometry.normals.insert(geometry.normals.end(), localNormals.begin(),
                                    localNormals.end());
            if (indexAccessor) {
                std::vector<std::uint32_t> localIndices;
                if (!read_index_accessor(*indexAccessor, views[indexAccessor->bufferView], buffers,
                                         cancel, positionAccessor.count, localIndices, error))
                    return failed(path, generation, sourceStamp, error);
                if (localIndices.size() % 3u != 0u)
                    return failed(path, generation, sourceStamp,
                                  "glTF index count is not divisible by three");
                if (localIndices.size() / 3u > kMaxTriangles - geometry.indices.size() / 3u)
                    return failed(path, generation, sourceStamp,
                                  "glTF triangle count exceeds the preview limit");
                for (const auto index : localIndices)
                    geometry.indices.push_back(static_cast<std::uint32_t>(vertexOffset + index));
            } else {
                if (positionAccessor.count % 3u != 0u ||
                    positionAccessor.count / 3u > kMaxTriangles - geometry.indices.size() / 3u)
                    return failed(path, generation, sourceStamp,
                                  "glTF non-indexed POSITION count is not a triangle list");
                for (std::size_t index = 0; index < positionAccessor.count; ++index)
                    geometry.indices.push_back(static_cast<std::uint32_t>(vertexOffset + index));
            }
        }
    }
    const bool motionOnly = !meshCount && animationSkeleton &&
                            std::any_of(animationMetadata.begin(), animationMetadata.end(),
                                        [](const auto &entry) { return bool(entry.cpuClip); });
    if (!motionOnly && (geometry.vertices.empty() || geometry.indices.empty()))
        return failed(path, generation, sourceStamp, "glTF contains no previewable geometry");

    auto snapshot = std::make_shared<EditorModelPreviewSnapshot>();
    snapshot->sourceFormat = vrma ? "vrma" : vrm ? "vrm" : binary ? "glb" : "gltf";
    snapshot->revision = revision(path, sourceStamp, geometry.vertices.size(),
                                  geometry.indices.size() / 3u, snapshot->sourceFormat);
    snapshot->vertexCount = geometry.vertices.size();
    snapshot->triangleCount = geometry.indices.size() / 3u;
    snapshot->objectCount = instances.size();
    snapshot->meshCount = meshCount;
    snapshot->primitiveCount = primitiveCount;
    snapshot->materialCount = materialMetadata.size();
    snapshot->textureCount = textureMetadata.size();
    snapshot->imageCount = imageMetadata.size();
    snapshot->animationCount = animationMetadata.size();
    if (!morphs->targets.empty())
        snapshot->morphs = std::move(morphs);
    if (!skinJoints.empty()) {
        auto skin = std::make_shared<animation::SkinBinding>();
        if (!skin->bind(*animationSkeleton, std::move(skinJoints), std::move(skinWeights)))
            return failed(path, generation, sourceStamp,
                          "glTF skin has invalid inverse bind matrices or vertex weights");
        snapshot->skin = std::move(skin);
    }
    for (auto &vertex : geometry.vertices)
        vertex.z = -vertex.z;
    for (auto &normal : geometry.normals)
        normal.z = -normal.z;
    for (std::size_t i = 0; i + 2 < geometry.indices.size(); i += 3)
        std::swap(geometry.indices[i + 1], geometry.indices[i + 2]);
    if (!motionOnly)
        calculate_bounds_and_wire(geometry, *snapshot, cancel);
    if (!motionOnly && !snapshot->wireSegments)
        return failed(path, generation, sourceStamp, "model preview cancelled");
    snapshot->vertices =
        std::make_shared<const std::vector<math::Vec3>>(std::move(geometry.vertices));
    snapshot->indices =
        std::make_shared<const std::vector<std::uint32_t>>(std::move(geometry.indices));
    if (geometry.hasTextureCoordinates) {
        snapshot->textureCoordinates =
            std::make_shared<const std::vector<math::Vec2>>(std::move(geometry.textureCoordinates));
    }
    if (geometry.hasNormals) {
        snapshot->normals =
            std::make_shared<const std::vector<math::Vec3>>(std::move(geometry.normals));
    }
    snapshot->materials = std::make_shared<const std::vector<EditorModelMaterialPreview>>(
        std::move(materialMetadata));
    snapshot->textures =
        std::make_shared<const std::vector<EditorModelTexturePreview>>(std::move(textureMetadata));
    snapshot->images =
        std::make_shared<const std::vector<EditorModelImagePreview>>(std::move(imageMetadata));
    snapshot->imageArtifacts =
        std::make_shared<const std::vector<EditorModelTextureArtifact>>(std::move(imageArtifacts));
    if (!nodeMetadata.empty()) {
        const auto *extensions = member(root, "extensions");
        if (extensions) {
            auto *avatar = member(*extensions, "VRMC_vrm");
            if (!avatar)
                avatar = member(*extensions, "VRMC_vrm_animation");
            const bool legacy = !avatar;
            if (legacy)
                avatar = member(*extensions, "VRM");
            const auto *humanoid = avatar ? member(*avatar, "humanoid") : nullptr;
            const auto *bones = humanoid ? member(*humanoid, "humanBones") : nullptr;
            auto bind = [&](std::string name, const JsonValue &entry) {
                std::size_t node;
                if (!number_to_size(member(entry, "node"), nodeMetadata.size() - 1, node) ||
                    name.empty())
                    return false;
                // 0.x calls the first two thumb joints proximal/intermediate.
                if (legacy)
                    for (const std::string side : {"leftThumb", "rightThumb"}) {
                        if (name == side + "Proximal")
                            name = side + "Metacarpal";
                        else if (name == side + "Intermediate")
                            name = side + "Proximal";
                    }
                snapshot->humanoidBones.emplace_back(std::move(name), nodeMetadata[node].bone);
                return true;
            };
            if (bones && legacy && bones->kind() == JsonValue::Kind::Array) {
                for (const auto &entry : bones->array_items()) {
                    std::string name;
                    if (!string_value(member(entry, "bone"), name) || !bind(name, entry))
                        return failed(path, generation, sourceStamp, "Invalid VRM humanoid node");
                }
            } else if (bones && !legacy && bones->kind() == JsonValue::Kind::Object) {
                for (const auto &entry : bones->object_items())
                    if (!bind(entry.first, entry.second))
                        return failed(path, generation, sourceStamp,
                                      "Invalid VRMC_vrm humanoid node");
            } else if (bones)
                return failed(path, generation, sourceStamp, "Invalid VRM humanoid table");
        }
        snapshot->nodes =
            std::make_shared<const std::vector<EditorModelNodePreview>>(std::move(nodeMetadata));
        snapshot->animationSkeleton = std::move(animationSkeleton);
    }
    snapshot->vertexBones =
        std::make_shared<const std::vector<animation::BoneIndex>>(std::move(geometry.vertexBones));
    snapshot->animations = std::make_shared<const std::vector<EditorModelAnimationPreview>>(
        std::move(animationMetadata));
    if (motionOnly && !build_skeleton_preview(*snapshot))
        return failed(path, generation, sourceStamp, "Empty skeletal hierarchy");
    EditorModelPreviewResult result;
    result.generation = generation;
    result.sourceStamp = sourceStamp;
    result.path = path;
    result.snapshot = std::move(snapshot);
    return result;
}

EditorModelPreviewResult load_editor_gltf_preview(const FileSystemService &files,
                                                  std::string_view relativePath,
                                                  std::uint64_t generation,
                                                  std::uint64_t sourceStamp,
                                                  const std::atomic_bool *cancel) {
    const std::string path(relativePath);
    const auto absolute = files.resolve_existing(path);
    if (absolute.empty())
        return failed(path, generation, sourceStamp,
                      "model path is outside the project or no longer exists");
    std::vector<std::uint8_t> source;
    std::string error;
    if (!read_file_bytes(absolute, kMaxSourceBytes, source, error))
        return failed(path, generation, sourceStamp, error);
    return load_editor_gltf_preview_source(files, path, source, generation, sourceStamp, cancel);
}

EditorModelPreviewResult
load_editor_gltf_preview_bytes(const FileSystemService &files, std::string_view relativePath,
                               const std::vector<std::uint8_t> &sourceBytes,
                               std::uint64_t generation, std::uint64_t sourceStamp,
                               const std::atomic_bool *cancel) {
    const std::string path(relativePath);
    if (sourceBytes.size() > kMaxSourceBytes)
        return failed(path, generation, sourceStamp,
                      "model source bytes exceed the 128 MiB preview limit");
    return load_editor_gltf_preview_source(files, path, sourceBytes, generation, sourceStamp,
                                           cancel);
}

} // namespace shinkou::editor

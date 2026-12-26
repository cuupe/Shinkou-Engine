#include "shinkou/editor/EditorDocument.h"
#include "shinkou/reflection/Serialization.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace shinkou::editor {
namespace {
constexpr std::size_t maxObjects = 100000;

// The array is flat. Quoting every payload preserves the scalar grammar and
// keeps delimiters in URIs and strings unambiguous.
constexpr std::pair<PropertyType, std::string_view> elementTypes[] = {
    {PropertyType::Bool, "bool"},            {PropertyType::Integer, "int"},
    {PropertyType::UnsignedInteger, "uint"}, {PropertyType::Number, "number"},
    {PropertyType::String, "string"},        {PropertyType::Vec2, "vec2"},
    {PropertyType::Vec3, "vec3"},            {PropertyType::Quaternion, "quat"},
    {PropertyType::Transform, "transform"},  {PropertyType::Vec4, "vec4"},
    {PropertyType::Color, "color"},          {PropertyType::Enum, "enum"},
    {PropertyType::ObjectRef, "object"},     {PropertyType::AssetRef, "asset"}};

template <typename Variant> PropertyType value_type(const Variant &value) {
    return std::visit([](const auto &item) {
        return property_traits<std::decay_t<decltype(item)>>::type;
    }, value);
}

bool parse_array(std::string_view text, PropertyValue &value) {
    const auto skipSpace = [&] {
        const auto pos = text.find_first_not_of(" \r\n\t");
        text.remove_prefix(std::min(pos, text.size()));
    };
    const auto consume = [&](char token) {
        if (text.empty() || text.front() != token)
            return false;
        text.remove_prefix(1);
        return true;
    };
    PropertyArray result;
    skipSpace();
    if (!consume('['))
        return false;
    skipSpace();
    if (!consume(']')) {
        for (;;) {
            if (result.values.size() >= MaxPropertyArraySize)
                return false;
            const auto pos = text.find_first_of(" \r\n\t");
            if (pos == std::string_view::npos)
                return false;
            const auto name = text.substr(0, pos);
            PropertyType type = PropertyType::Unknown;
            for (const auto &item : elementTypes)
                if (item.second == name)
                    type = item.first;
            if (type == PropertyType::Unknown)
                return false;
            text.remove_prefix(pos);
            skipSpace();
            if (!consume('"'))
                return false;
            std::string payload;
            while (!consume('"')) {
                if (consume('\\') && (text.empty() || (text.front() != '"' && text.front() != '\\')))
                    return false;
                if (text.empty())
                    return false;
                payload.push_back(text.front());
                text.remove_prefix(1);
            }
            PropertyValue item;
            if (!parse_property_text(type, payload, item))
                return false;
            result.values.push_back(property_to_element(item));
            skipSpace();
            if (consume(']'))
                break;
            if (!consume(','))
                return false;
            skipSpace();
        }
    }
    skipSpace();
    if (!text.empty())
        return false;
    value = std::move(result);
    return true;
}
} // namespace

std::string property_text(const PropertyValue &value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<float>::max_digits10);
    std::visit(
        [&](const auto &v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
            } else if constexpr (std::is_same_v<T, bool>)
                out << (v ? "true" : "false");
            else if constexpr (std::is_same_v<T, double>)
                out << std::setprecision(std::numeric_limits<double>::max_digits10) << v;
            else if constexpr (std::is_same_v<T, math::Vec2>)
                out << v.x << ' ' << v.y;
            else if constexpr (std::is_same_v<T, math::Vec3>)
                out << v.x << ' ' << v.y << ' ' << v.z;
            else if constexpr (std::is_same_v<T, math::Quat> || std::is_same_v<T, math::Vec4>)
                out << v.x << ' ' << v.y << ' ' << v.z << ' ' << v.w;
            else if constexpr (std::is_same_v<T, math::Transform>)
                out << property_text(v.position) << ' ' << property_text(v.rotation) << ' '
                    << property_text(v.scale);
            else if constexpr (std::is_same_v<T, Color>)
                out << v.r << ' ' << v.g << ' ' << v.b << ' ' << v.a;
            else if constexpr (std::is_same_v<T, EnumValue>)
                out << v.value;
            else if constexpr (std::is_same_v<T, ObjectRef>)
                out << v.id;
            else if constexpr (std::is_same_v<T, AssetRef>)
                out << v.uri;
            else if constexpr (std::is_same_v<T, PropertyArray>) {
                out << '[';
                bool first = true;
                for (const auto &item : v.values) {
                    const auto type = value_type(item);
                    std::string_view name;
                    for (const auto &entry : elementTypes)
                        if (entry.first == type)
                            name = entry.second;
                    if (name.empty()) {
                        out.setstate(std::ios::failbit);
                        return;
                    }
                    out << (first ? "" : ", ") << name << ' '
                        << std::quoted(property_text(property_from_element(item)));
                    first = false;
                }
                out << ']';
            } else
                out << v;
        },
        value);
    return out ? out.str() : std::string{};
}

bool parse_property_text(PropertyType type, std::string_view text, PropertyValue &value) {
    if (type == PropertyType::Array)
        return parse_array(text, value);
    if (type == PropertyType::AssetRef) {
        PropertyValue asset = AssetRef{std::string(text)};
        if (!valid_property_value(asset))
            return false;
        value = std::move(asset);
        return true;
    }
    if (type == PropertyType::String) {
        value = std::string(text);
        return true;
    }
    if (type == PropertyType::Bool) {
        if (text == "true" || text == "1")
            value = true;
        else if (text == "false" || text == "0")
            value = false;
        else
            return false;
        return true;
    }
    if (type == PropertyType::Integer || type == PropertyType::UnsignedInteger ||
        type == PropertyType::Enum || type == PropertyType::ObjectRef) {
        if (text.empty())
            return false;
        if (type == PropertyType::Integer || type == PropertyType::Enum) {
            std::int64_t number{};
            const auto r = std::from_chars(text.data(), text.data() + text.size(), number);
            if (r.ec != std::errc{} || r.ptr != text.data() + text.size())
                return false;
            value = type == PropertyType::Enum ? PropertyValue{EnumValue{number}}
                                               : PropertyValue{number};
        } else {
            std::uint64_t number{};
            const auto r = std::from_chars(text.data(), text.data() + text.size(), number);
            if (r.ec != std::errc{} || r.ptr != text.data() + text.size())
                return false;
            value = type == PropertyType::ObjectRef ? PropertyValue{ObjectRef{number}}
                                                    : PropertyValue{number};
        }
        return true;
    }
    std::istringstream in{std::string(text)};
    in.imbue(std::locale::classic());
    if (type == PropertyType::Number) {
        double number{};
        if (!(in >> number) || !std::isfinite(number))
            return false;
        in >> std::ws;
        if (!in.eof())
            return false;
        value = number;
        return true;
    }
    float n[10]{};
    const int count = type == PropertyType::Vec2         ? 2
                      : type == PropertyType::Vec3       ? 3
                      : type == PropertyType::Quaternion ? 4
                      : type == PropertyType::Vec4       ? 4
                      : type == PropertyType::Color      ? 4
                      : type == PropertyType::Transform  ? 10
                                                         : 0;
    if (!count)
        return false;
    for (int i = 0; i < count; ++i) {
        if (i && !std::isspace(static_cast<char>(in.peek()), std::locale::classic()))
            return false;
        if (!(in >> n[i]) || !std::isfinite(n[i]))
            return false;
    }
    in >> std::ws;
    if (!in.eof())
        return false;
    PropertyValue parsed;
    switch (type) {
    case PropertyType::Vec2:
        parsed = math::Vec2{n[0], n[1]};
        break;
    case PropertyType::Vec3:
        parsed = math::Vec3{n[0], n[1], n[2]};
        break;
    case PropertyType::Vec4:
        parsed = math::Vec4{n[0], n[1], n[2], n[3]};
        break;
    case PropertyType::Color:
        parsed = Color{n[0], n[1], n[2], n[3]};
        break;
    case PropertyType::Quaternion:
        parsed = math::Quat{n[0], n[1], n[2], n[3]};
        break;
    case PropertyType::Transform: {
        math::Transform t;
        t.position = {n[0], n[1], n[2]};
        t.rotation = {n[3], n[4], n[5], n[6]};
        t.scale = {n[7], n[8], n[9]};
        parsed = t;
        break;
    }
    default:
        return false;
    }
    if (!valid_property_value(parsed))
        return false;
    value = std::move(parsed);
    return true;
}

namespace {
void register_document(reflection::TypeRegistry &r) {
    using namespace reflection;
    r.register_type(TypeBuilder<DocumentProperty>("editor.DocumentProperty")
                        .field("name", &DocumentProperty::name)
                        .field("type", &DocumentProperty::type)
                        .field("value", &DocumentProperty::value)
                        .take());
    r.register_type(make_vector_descriptor<DocumentProperty>("editor.Properties"));
    r.register_type(make_vector_descriptor<std::string>("editor.Strings"));
    r.register_type(TypeBuilder<DocumentComponent>("editor.DocumentComponent")
                        .field("type", &DocumentComponent::type)
                        .field("enabled", &DocumentComponent::enabled)
                        .field("properties", &DocumentComponent::properties)
                        .field("tags", &DocumentComponent::tags)
                        .take());
    r.register_type(make_vector_descriptor<DocumentComponent>("editor.Components"));
    r.register_type(TypeBuilder<DocumentObject>("editor.DocumentObject")
                        .field("name", &DocumentObject::name)
                        .field("parent", &DocumentObject::parent)
                        .field("active", &DocumentObject::active)
                        .field("components", &DocumentObject::components)
                        .field("ecs", &DocumentObject::ecs)
                        .take());
    r.register_type(make_vector_descriptor<DocumentObject>("editor.Objects"));
    r.register_type(TypeBuilder<EditorDocument>("editor.Document")
                        .field("version", &EditorDocument::version)
                        .field("selected", &EditorDocument::selected)
                        .field("objects", &EditorDocument::objects)
                        .take());
}

// Keep runtime ids out of the document, including heterogeneous array elements.
// Zero is reserved for null. All other values must belong to this document.
template <typename Map> bool remap_references(PropertyValue &value, const Map &map) {
    const auto apply = [&](auto &item) {
        auto *ref = std::get_if<ObjectRef>(&item);
        return !ref || !ref->id || map(ref->id);
    };
    if (auto *array = std::get_if<PropertyArray>(&value)) {
        for (auto &item : array->values)
            if (!apply(item))
                return false;
        return true;
    }
    return apply(value);
}

bool serialized(const PropertyDescriptor &p) {
    return has_flag(p.flags, PropertyFlags::Serialized) &&
           !has_flag(p.flags, PropertyFlags::RuntimeOnly);
}

bool compatible_type(PropertyType declared, PropertyType stored) {
    // Pre-typed animation assets and playback modes used string and unsigned
    // fields. Only their respective setters can opt into the old payloads.
    return declared == stored ||
           (declared == PropertyType::AssetRef && stored == PropertyType::String) ||
           (declared == PropertyType::Enum && stored == PropertyType::UnsignedInteger);
}

bool capture_objects(World &world, GameObject *root, ObjectId selection, EditorDocument &output,
                     std::string &error) {
    EditorDocument next;
    std::vector<GameObject *> objects;
    std::unordered_map<ObjectId, ObjectId> localIds;
    error.clear();
    // A native system can have edited local TRS since the last World tick.
    // Import those edits into the Transform that the document serializes.
    if (world.ecs_object_count())
        world.refresh_transforms();
    const auto visit = [&](const auto &self, GameObject &object, std::int32_t parent) -> void {
        if (!error.empty() || object.destroy_requested())
            return;
        // World rebuilds both transform columns from the serialized local
        // pose. Additional native payloads still need their own codec.
        if (object.has_ecs_entity()) {
            const auto loc = world.ecs().store().locate(object.ecs_entity());
            const auto *archetype = loc.chunk ? loc.chunk->archetype : nullptr;
            if (!archetype || archetype->types().size() !=
                                  1u + unsigned(archetype->has(ecs::type_id<ecs::LocalTransform>())) ||
                !archetype->has(ecs::type_id<ecs::LocalToWorld>())) {
                error = "Object contains ECS runtime data without a scene codec: " +
                        std::string(object.name());
                return;
            }
        }
        if (objects.size() >= maxObjects) {
            error = "Scene object count exceeds the document limit";
            return;
        }
        const auto index = static_cast<std::int32_t>(objects.size());
        if (object.id() == selection)
            next.selected = index;
        objects.push_back(&object);
        localIds.emplace(object.id(), objects.size());
        next.objects.push_back({std::string(object.name()), parent, object.active_self(), {},
                                object.has_ecs_entity()});
        for (const auto &child : object.children())
            if (child)
                self(self, *child, index);
    };
    if (root) {
        if (root->destroy_requested()) {
            error = "Prefab root is unavailable";
            return false;
        }
        visit(visit, *root, -1);
    } else {
        world.each_object([&](GameObject &object) { visit(visit, object, -1); });
    }
    if (!error.empty())
        return false;

    // All ids are known now, so forward references and cycles are safe.
    const auto toLocalId = [&](ObjectId &id) {
        const auto it = localIds.find(id);
        if (it != localIds.end()) {
            id = it->second;
            return true;
        }
        const auto *target = world.find_object(id);
        if (target && !target->destroy_requested())
            return false;
        id = 0;
        return true;
    };
    for (std::size_t i = 0; i < objects.size(); ++i) {
        auto &entry = next.objects[i];
        auto &object = *objects[i];
        entry.components.reserve(object.component_count());
        for (std::size_t j = 0; j < object.component_count(); ++j) {
            auto *component = object.component_at(j);
            if (!component)
                continue;
            auto &c = entry.components.emplace_back();
            c.type = component->registered_type_name();
            c.enabled = component->enabled();
            // Retain the version 1 wire field as the single source of tag data.
            const auto *tags = dynamic_cast<const components::TagComponent *>(component);
            if (tags)
                c.tags = tags->tags();
            for (const auto &p : component->properties()) {
                if (!p.get || !serialized(p) || (tags && p.name == "tags"))
                    continue;
                auto value = p.get();
                if (!valid_property_value(value) || value_type(value) != p.type) {
                    error = "Invalid property: " + c.type + "." + p.name;
                    return false;
                }
                if (!remap_references(value, toLocalId)) {
                    error = "Object reference outside captured " +
                            std::string(root ? "subtree: " : "scene: ") + c.type + "." + p.name;
                    return false;
                }
                c.properties.push_back({p.name, static_cast<std::uint32_t>(p.type),
                                        property_text(value)});
            }
        }
    }
    output = std::move(next);
    return true;
}
} // namespace

bool EditorDocument::capture(World &world, ObjectId selection, EditorDocument &document,
                             std::string &error) {
    return capture_objects(world, nullptr, selection, document, error);
}

bool EditorDocument::capture_subtree(GameObject &root, EditorDocument &output, std::string &error) {
    return capture_objects(root.world(), &root, root.id(), output, error);
}

bool EditorDocument::instantiate(World &world, ObjectId parentId, ObjectId &selection,
                                 std::string &error) const {
    if (version != 1 || objects.size() > maxObjects || selected < -1 ||
        selected >= static_cast<std::int32_t>(objects.size())) {
        error = "Invalid scene version, selection or object count";
        return false;
    }
    auto *parent = parentId ? world.find_object(parentId) : nullptr;
    if (parentId && (!parent || parent->destroy_requested())) {
        error = "Prefab parent is unavailable";
        return false;
    }
    const auto types = world.component_types();
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto &entry = objects[i];
        if (entry.parent < -1 || entry.parent >= static_cast<std::int32_t>(i)) {
            error = "Invalid scene parent order";
            return false;
        }
        std::unordered_set<std::string_view> seen;
        for (const auto &c : entry.components) {
            if (!std::binary_search(types.begin(), types.end(), c.type) ||
                (!seen.insert(c.type).second && !world.allows_multiple(c.type))) {
                error = "Unknown or duplicate component: " + c.type;
                return false;
            }
        }
    }

    // Build an inactive replacement alongside the current scene. Each component
    // instance gets its own setter target, even when the type appears twice.
    std::vector<ObjectId> created;
    created.reserve(objects.size());
    std::vector<ObjectId> roots;
    std::vector<std::pair<ComponentId, const DocumentComponent *>> pending;
    const auto rollback = [&] {
        for (auto id : roots)
            if (auto *object = world.find_object(id))
                object->destroy();
        return false;
    };
    for (const auto &entry : objects) {
        const auto storage = entry.ecs ? ObjectStorage::Ecs : ObjectStorage::Regular;
        const auto ownerId = entry.parent < 0 ? parentId : created[entry.parent];
        auto *owner = ownerId ? world.find_object(ownerId) : nullptr;
        if (ownerId && (!owner || owner->destroy_requested())) {
            error = "Scene parent removed during instantiation";
            return rollback();
        }
        auto &object = owner ? owner->create_child(entry.name, storage)
                             : world.create_object(entry.name, storage);
        if (entry.parent < 0)
            roots.push_back(object.id());
        created.push_back(object.id());
        object.set_active(entry.parent >= 0 && entry.active);
        for (const auto &c : entry.components) {
            Component *component = c.type == "Transform" ? object.transform_component()
                                                         : object.add_component(c.type);
            if (!component) {
                error = "Cannot create component: " + c.type;
                return rollback();
            }
            component->set_enabled(c.enabled);
            pending.emplace_back(component->id(), &c);
        }
    }

    const auto toRuntimeId = [&](ObjectId &id) {
        if (id > created.size())
            return false;
        id = created[static_cast<std::size_t>(id - 1)];
        return true;
    };
    for (const auto &[id, data] : pending) {
        auto *component = world.find_component(id);
        if (!component) {
            error = "Component removed during instantiation: " + data->type;
            return rollback();
        }
        const auto descriptors = component->properties();
        std::unordered_set<std::string_view> seen;
        for (const auto &p : data->properties) {
            const auto descriptor = std::find_if(descriptors.begin(), descriptors.end(),
                                                 [&](const auto &d) { return d.name == p.name; });
            const auto type = static_cast<PropertyType>(p.type);
            PropertyValue value;
            if (descriptor == descriptors.end() || !descriptor->editable() ||
                !serialized(*descriptor) || !compatible_type(descriptor->type, type) ||
                !seen.insert(p.name).second ||
                !parse_property_text(type, p.value, value) ||
                !remap_references(value, toRuntimeId) || !descriptor->set(value) ||
                world.find_component(id) != component) {
                error = "Invalid property: " + data->type + "." + p.name;
                return rollback();
            }
        }
        if (!data->tags.empty()) {
            auto *tags = dynamic_cast<components::TagComponent *>(component);
            if (!tags || seen.count("tags")) {
                error = "Unexpected or duplicate tag data: " + data->type;
                return rollback();
            }
            for (const auto &tag : data->tags)
                tags->add(tag);
        }
    }
    for (std::size_t i = 0; i < created.size(); ++i) {
        auto *object = world.find_object(created[i]);
        if (!object || object->destroy_requested()) {
            error = "Object removed during instantiation";
            return rollback();
        }
        if (objects[i].parent < 0 && objects[i].active)
            object->set_active(true);
    }
    selection = selected < 0 ? 0 : created[static_cast<std::size_t>(selected)];
    error.clear();
    return true;
}

bool EditorDocument::restore(World &world, ObjectId &selection, std::string &error) const {
    std::vector<ObjectId> oldRoots;
    world.each_object([&](const GameObject &object) { oldRoots.push_back(object.id()); });
    ObjectId replacement{};
    if (!instantiate(world, 0, replacement, error))
        return false;
    for (auto id : oldRoots)
        if (auto *object = world.find_object(id))
            object->destroy();
    selection = replacement;
    return true;
}

bool EditorDocument::to_json(std::string &json, std::string &error) const {
    reflection::TypeRegistry r;
    register_document(r);
    const auto result =
        reflection::serialize_json(r, reflection::type_id<EditorDocument>(), this, json, {true});
    error = result.message;
    return static_cast<bool>(result);
}
bool EditorDocument::from_json(std::string_view json, EditorDocument &document,
                               std::string &error) {
    if (json.size() > 16 * 1024 * 1024) {
        error = "Scene document exceeds 16 MiB";
        return false;
    }
    reflection::TypeRegistry r;
    register_document(r);
    EditorDocument next;
    const auto result =
        reflection::deserialize_json(r, reflection::type_id<EditorDocument>(), json, &next);
    error = result.message;
    if (!result)
        return false;
    if (next.version != 1) {
        error = "Unsupported scene version";
        return false;
    }
    document = std::move(next);
    return true;
}
} // namespace shinkou::editor

#include "shinkou/components/AnimationComponents.h"
#include "shinkou/components/MotionComponents.h"
#include "shinkou/editor/EditorDocument.h"
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
using namespace shinkou::editor;

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

void text_round_trip() {
    const PropertyArray source{{true, INT64_MIN, UINT64_MAX, 1.2345678901234567,
                                std::string("a, \"b\" [c] \\d\n"), math::Vec2{1, -2},
                                math::Vec3{1, 2, 3}, math::Quat{0, 0, 0, 1}, math::Transform{},
                                math::Vec4{1, 2, -3, std::numeric_limits<float>::max()},
                                Color{0, .25f, 1, .5f}, EnumValue{-17}, ObjectRef{UINT64_MAX},
                                AssetRef{"project://sprites/a,b.png"}}};
    PropertyValue result;
    const auto text = property_text(source);
    require(parse_property_text(PropertyType::Array, text, result), "Mixed array rejected");
    const auto &items = std::get<PropertyArray>(result).values;
    require(items.size() == source.values.size() && property_text(result) == text &&
                std::get<double>(items[3]) == 1.2345678901234567 &&
                std::get<std::string>(items[4]) == std::get<std::string>(source.values[4]) &&
                std::get<EnumValue>(items[11]).value == -17 &&
                std::get<ObjectRef>(items[12]).id == UINT64_MAX,
            "Array changed type, precision or escaping");
    require(parse_property_text(PropertyType::Array, " [ ] ", result) &&
                std::get<PropertyArray>(result).values.empty(), "Empty array rejected");
    result = true;
    for (const auto *s : {"[", "[]junk", "[string text]", "[uint \"1\",]",
                          "[object \"-1\"]", "[string \"unterminated]", "[array \"[]\"]",
                          "[string \"\\q\"]", "[color \"0 0 0 inf\"]", "[vec4 \"1 2 3\"]"})
        require(!parse_property_text(PropertyType::Array, s, result), s);
    require(!parse_property_text(PropertyType::Vec4, "1-2 3 4", result) &&
                !parse_property_text(PropertyType::Color, "0 0 0 1e70", result) &&
                !parse_property_text(PropertyType::AssetRef, std::string_view("a\0b", 3), result) &&
                !parse_property_text(PropertyType::Enum, "9223372036854775808", result) &&
                !parse_property_text(PropertyType::ObjectRef, "18446744073709551616", result) &&
                !parse_property_text(PropertyType::Quaternion, "0 0 0 0", result) &&
                std::get<bool>(result), "Invalid value accepted or output modified on failure");
    std::string tooMany = "[bool \"1\"";
    for (std::size_t i = 0; i < MaxPropertyArraySize; ++i)
        tooMany += ",bool \"1\"";
    tooMany += ']';
    require(!parse_property_text(PropertyType::Array, tooMany, result) && std::get<bool>(result),
            "Oversized array accepted");
}

class Links final : public Component {
  public:
    ObjectRef target;
    PropertyArray links;
    ObjectId targetOnEnable{};
    std::string_view type_name() const noexcept override { return "Links"; }

  protected:
    void define_properties(PropertyBuilder &builder) override {
        builder.add("target", &target);
        builder.add("links", &links);
    }
    void on_enable() override { targetOnEnable = target.id; }
};

class RemoveLinks final : public Component {
    void on_attach() override { game_object().remove_component<Links>(); }
};

DocumentComponent &component(DocumentObject &object, std::string_view type) {
    for (auto &item : object.components)
        if (item.type == type)
            return item;
    throw std::runtime_error("Missing component: " + std::string(type));
}

DocumentProperty &property(DocumentComponent &component, std::string_view name) {
    for (auto &item : component.properties)
        if (item.name == name)
            return item;
    throw std::runtime_error("Missing property: " + std::string(name));
}

PropertyValue read(Component &component, std::string_view name) {
    for (const auto &item : component.properties())
        if (item.name == name)
            return item.get();
    throw std::runtime_error("Missing property: " + std::string(name));
}

void check_instance(GameObject &root) {
    require(root.children().size() == 1, "Missing child");
    auto &child = *root.children().front();
    auto *links = root.get_component<Links>();
    auto *back = child.get_component<Links>();
    require(root.storage() == ObjectStorage::Ecs && root.get_ecs_component<ecs::LocalToWorld>() &&
                child.storage() == ObjectStorage::Regular && !child.has_ecs_entity(),
            "Mixed object storage changed");
    require(links && back && links->target.id == child.id() && back->target.id == root.id() &&
                links->targetOnEnable == child.id() && back->targetOnEnable == root.id(),
            "Forward or back references missing at activation");
    const auto &items = links->links.values;
    require(items.size() == 4 && std::get<ObjectRef>(items[0]).id == child.id() &&
                std::get<ObjectRef>(items[1]).id == root.id() &&
                std::get<ObjectRef>(items[2]).id == 0 && std::get<std::uint64_t>(items[3]) == 2,
            "Reference remap confused object ids, null, or ordinary integers");
    const auto sources = root.get_components<AudioSourceComponent>();
    require(sources.size() == 2 && sources[0]->clipPath == "left" && sources[0]->enabled() &&
                sources[1]->clipPath == "right" && !sources[1]->enabled(),
            "Repeated component order, data or enabled state changed");
    const auto *tags = root.get_component<TagComponent>();
    require(tags && tags->has("hero") && tags->has("local"), "Tag data lost");
    auto *follow = root.get_component<FollowComponent>();
    auto *animator = root.get_component<AnimatorComponent>();
    require(follow && animator && std::get<ObjectRef>(read(*follow, "target")).id == child.id(),
            "Follow target does not belong to this instance");
    const auto sockets = std::get<PropertyArray>(read(*animator, "sockets"));
    require(sockets.values.size() == 2 && std::get<ObjectRef>(sockets.values[0]).id == child.id() &&
                std::get<std::uint64_t>(sockets.values[1]) == 4,
            "Animator socket target or bone changed");
}

void instance_round_trip() {
    World world;
    require(world.register_component_type<Links>("Links"), "Could not register test component");
    require(world.register_component_type<RemoveLinks>("RemoveLinks"), "Registration failed");
    auto &parent = world.create_object("Container");
    auto &root = parent.create_child("Root", ObjectStorage::Ecs);
    auto &child = root.create_child("Child");
    auto *links = root.add_component<Links>();
    links->target = {child.id()};
    links->links.values = {ObjectRef{child.id()}, ObjectRef{root.id()}, ObjectRef{}, std::uint64_t{2}};
    child.add_component<Links>()->target = {root.id()};
    require(root.add_component<FollowComponent>()->follow(child), "Follow setup failed");
    require(root.add_component<AnimatorComponent>()->set_property(
                "sockets", PropertyArray{{ObjectRef{child.id()}, std::uint64_t{4}}}),
            "Socket setup failed");
    auto *tags = root.add_component<TagComponent>();
    tags->add("hero");
    tags->add("local");
    root.add_component<AudioSourceComponent>()->clipPath = "left";
    auto *second = root.add_component<AudioSourceComponent>();
    require(second != nullptr, "AudioSource should allow multiple instances");
    second->clipPath = "right";
    second->set_enabled(false);

    EditorDocument saved, prefab;
    std::string error, json;
    require(EditorDocument::capture_subtree(root, saved, error), error);
    auto &data = component(saved.objects[0], "Links");
    require(property(data, "target").value == "2" &&
                property(data, "links").value == R"([object "2", object "1", object "0", uint "2"])",
            "Runtime ids leaked into the document");
    require(component(saved.objects[0], "Tag").properties.empty(), "Tags stored twice");
    require(saved.to_json(json, error) && EditorDocument::from_json(json, prefab, error), error);
    ObjectId firstId{}, secondId{};
    require(prefab.instantiate(world, parent.id(), firstId, error), error);
    require(prefab.instantiate(world, parent.id(), secondId, error), error);
    require(firstId && secondId && firstId != secondId, "Repeated instantiation reused an id");
    check_instance(*world.find_object(firstId));
    check_instance(*world.find_object(secondId));

    links->links.values[0] = ObjectRef{parent.id()};
    require(!EditorDocument::capture_subtree(root, saved, error) &&
                error.find("subtree") != std::string::npos && saved.objects.size() == 2,
            "External array reference accepted or failed capture overwrote output");
    links->links.values[0] = ObjectRef{child.id()};
    links->target = {parent.id()};
    require(!EditorDocument::capture_subtree(root, saved, error), "External target accepted");
    links->target = {child.id()};

    const auto count = world.object_count();
    const auto failed_restore = [&](const EditorDocument &bad) {
        auto selection = secondId;
        require(!bad.restore(world, selection, error) && !error.empty() &&
                    selection == secondId && world.object_count() == count &&
                    world.ecs_object_count() == 3 &&
                    world.find_object(root.id()) == &root,
                "Invalid document was not rolled back");
    };
    auto bad = prefab;
    property(component(bad.objects[0], "Links"), "target").value = "3";
    failed_restore(bad);
    bad = prefab;
    bad.objects[0].components.push_back({"RemoveLinks", true, {}, {}});
    failed_restore(bad);
    bad = prefab;
    property(component(bad.objects[1], "Links"), "links").value = R"([object "3"])";
    failed_restore(bad);
    bad = prefab;
    property(component(bad.objects[0], "Animator"), "sockets").value = R"([object "1", uint "4"])";
    failed_restore(bad);
    bad = prefab;
    bad.objects[1].components.push_back(component(bad.objects[1], "Transform"));
    failed_restore(bad);
    bad = prefab;
    auto &badLinks = component(bad.objects[0], "Links");
    badLinks.properties.push_back(property(badLinks, "target"));
    failed_restore(bad);

    require(EditorDocument::capture(world, firstId, saved, error), error);
    ObjectId selected{};
    require(saved.restore(world, selected, error), error);
    require(selected && selected != firstId && world.object_count() == count, "Restore lost selection");
    check_instance(*world.find_object(selected));
}

void mixed_storage_and_deleted_target() {
    World world;
    require(world.register_component_type<Links>("Links"), "Could not register test component");
    auto &root = world.create_object("Parent");
    auto &child = root.create_child("ECS child", ObjectStorage::Ecs);
    child.transform_component()->set_position({4, 5, 6});
    auto &victim = world.create_object("Removed");
    auto *links = child.add_component<Links>();
    links->target = {victim.id()};
    links->links.values = {ObjectRef{victim.id()}};
    victim.destroy();

    EditorDocument document;
    std::string error;
    require(EditorDocument::capture(world, child.id(), document, error), error);
    ObjectId selected{};
    require(document.restore(world, selected, error), error);
    auto *copy = world.find_object(selected);
    require(copy && copy->storage() == ObjectStorage::Ecs && copy->parent() &&
                copy->parent()->storage() == ObjectStorage::Regular,
            "ECS child or regular parent lost");
    links = copy->get_component<Links>();
    require(links && !links->target.id && links->links.values.size() == 1 &&
                !std::get<ObjectRef>(links->links.values[0]).id,
            "Deleted object survived as a stale reference");
    world.refresh_transforms();
    const auto *pose = copy->get_ecs_component<ecs::LocalToWorld>();
    require(pose && math::TransformPoint(pose->matrix, {}).x == 4, "ECS matrix not regenerated");

    struct Extra { int value{}; };
    copy->add_ecs_component<Extra>().value = 42;
    require(!EditorDocument::capture(world, selected, document, error) &&
                !EditorDocument::capture_subtree(*copy, document, error) &&
                copy->get_ecs_component<Extra>()->value == 42 && document.objects.size() == 2,
            "Raw ECS data was silently lost");
}

void legacy_properties() {
    World world;
    EditorDocument legacy;
    constexpr auto json = R"({"version":1,"selected":0,"objects":[
        {"name":"Actor","parent":-1,"active":true,"components":[
            {"type":"Animator","enabled":true,"tags":[],"properties":[
                {"name":"asset","type":5,"value":"motions/run"},
                {"name":"mode","type":3,"value":"2"}]},
            {"type":"Tag","enabled":true,"properties":[],"tags":["player"]}]}]})";
    ObjectId selection{};
    std::string error;
    require(EditorDocument::from_json(json, legacy, error), error);
    require(legacy.restore(world, selection, error), error);
    const auto *actor = world.find_object(selection);
    require(actor && actor->storage() == ObjectStorage::Regular, "Legacy storage changed");
    const auto *animator = actor->get_component<AnimatorComponent>();
    require(animator && animator->asset == "motions/run" &&
                static_cast<int>(animator->mode) == 2 && actor->get_component<TagComponent>()->has("player"),
            "Legacy asset, enum or tags failed migration");
    require(EditorDocument::capture(world, selection, legacy, error), error);
    auto &saved = component(legacy.objects.front(), "Animator");
    require(property(saved, "asset").type == static_cast<std::uint32_t>(PropertyType::AssetRef) &&
                property(saved, "mode").type == static_cast<std::uint32_t>(PropertyType::Enum),
            "Migrated fields did not use typed metadata");
    property(saved, "mode").value = "-1";
    require(!legacy.restore(world, selection, error) && world.find_object(selection) == actor,
            "Invalid enum did not roll back");
}
} // namespace

int main() {
    try {
        text_round_trip();
        instance_round_trip();
        mixed_storage_and_deleted_target();
        legacy_properties();
        std::cout << "Property document tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

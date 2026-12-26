#include "shinkou/World.h"
#include "shinkou/editor/EditorLayer.h"
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>

using namespace shinkou;
using namespace shinkou::editor;
namespace {
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
bool near(math::Vec3 a,math::Vec3 b,float tolerance=0.001f){return math::Length(a-b)<tolerance;}
void rotation_roundtrip(math::Vec3 degrees) {
    const auto q=math::FromEulerXYZ(degrees*math::Radians(1));
    for(const auto source:{q,math::Quat{-q.x,-q.y,-q.z,-q.w}}) {
        const auto r=math::FromEulerXYZ(math::ToEulerXYZ(source));
        for(const auto axis:{math::Vec3{1,0,0},math::Vec3{0,1,0},math::Vec3{0,0,1}})
            require(near(math::Rotate(q,axis),math::Rotate(r,axis),0.0015f),"Euler XYZ orientation round-trip failed");
    }
}

struct InspectorProbe final : Component {
    static constexpr bool allowMultiple = true;
    enum class Mode { Idle = -2, Follow = 7 };
    Mode mode{Mode::Idle};
    math::Vec4 weights{};
    Color tint{};
    ObjectRef target{};
    AssetRef icon{};
    PropertyArray items{};
    void define_properties(PropertyBuilder &builder) override {
        builder.add_enum("mode", &mode, {{-2, "Idle"}, {7, "Follow"}});
        builder.add("weights", &weights);
        builder.add("tint", &tint);
        builder.add("target", &target);
        builder.add("icon", &icon);
        builder.add("items", &items);
    }
};

void multiple_instance_edits() {
    World world;
    require(world.register_component_type<InspectorProbe>("InspectorProbe"), "probe registration");
    EditorLayer editor;
    editor.execute_command(EditorCommand::CreateEmpty, {}, world);
    const auto owner = [&]() -> GameObject & {
        auto *selected = world.find_object(editor.layout().selectedObject);
        require(selected != nullptr, "inspector owner disappeared");
        return *selected;
    };
    auto &child = owner().create_child("Target");
    for (int i = 0; i < 2; ++i)
        editor.execute_command(EditorCommand::AddComponent, "InspectorProbe", world);
    auto probes = owner().get_components<InspectorProbe>();
    require(probes.size() == 2, "repeatable inspector component rejected");
    const auto first = std::to_string(probes.front()->id()) + ":";
    const auto second = std::to_string(probes.back()->id()) + ":";
    EditorUiModel model;
    model.select_object(owner().id());
    model.set_object_filter("does not match anything");
    model.sync(world);
    const auto field = [&](const std::string &id) -> const EditorInspectorField & {
        for (const auto &f : model.inspector_fields())
            if (f.id == id)
                return f;
        throw std::runtime_error("missing inspector field " + id);
    };
    require(field("enabled:" + std::to_string(probes[1]->id())).instanceNumber == 2,
            "repeated groups are indistinguishable");
    const auto choices = field(first + "mode").choices;
    require(choices && choices->size() == 2 && choices->at(0).value == "-2" &&
                choices->at(1).label == "Follow", "enum values not bound to labels");
    const auto targets = field(first + "target").choices;
    require(targets && targets == field(second + "target").choices && targets->size() == 3 &&
                targets->front().value == "0", "reference targets filtered or missing");
    child.set_name("Renamed");
    model.sync(world);
    require(field(first + "target").choices != targets &&
                field(first + "target").choices->back().label.find("Renamed") != std::string::npos,
            "renamed target left stale options");

    const auto command = [&](EditorCommand cmd) { editor.execute_command(cmd, {}, world); };
    require(editor.edit_inspector_value(first + "mode", EnumValue{7}) &&
                !editor.edit_inspector_value(first + "mode", EnumValue{3}), "enum validation");
    command(EditorCommand::Undo);
    require(probes.front()->mode == InspectorProbe::Mode::Idle, "undo targeted wrong instance");
    command(EditorCommand::Redo);
    require(probes.front()->mode == InspectorProbe::Mode::Follow &&
                probes.back()->mode == InspectorProbe::Mode::Idle, "redo targeted wrong instance");
    const auto invalid = std::numeric_limits<float>::quiet_NaN();
    require(editor.edit_inspector_value(second + "weights", math::Vec4{1, 2, 3, 4}) &&
                editor.edit_inspector_value(second + "tint", Color{1, 0, 0, .5f}) &&
                editor.edit_inspector_value(second + "icon", AssetRef{"assets/icon.png"}) &&
                !editor.edit_inspector_value(second + "weights", math::Vec4{0, 0, 0, invalid}) &&
                !editor.edit_inspector_value(second + "tint", Color{0, 0, 0, invalid}) &&
                !editor.edit_inspector_value(first + "target", ObjectRef{99999}) &&
                !editor.edit_inspector_value(first + "items", PropertyArray{{ObjectRef{99999}}}),
            "new property types or invalid value handling failed");
    require(editor.edit_inspector_value(first + "target", ObjectRef{child.id()}) &&
                editor.edit_inspector_value(first + "items",
                    PropertyArray{{std::string("tag"), ObjectRef{child.id()}, ObjectRef{}}}),
            "reference edits rejected");
    command(EditorCommand::CreateChild);
    command(EditorCommand::Undo);
    probes = owner().get_components<InspectorProbe>();
    require(probes.size() == 2 && owner().children().size() == 1 &&
                probes[1]->weights.w == 4 && probes[1]->tint.a == .5f &&
                probes[1]->icon.uri == "assets/icon.png", "structural undo lost typed instance data");
    const auto restoredChild = owner().children().front()->id();
    command(EditorCommand::Undo);
    command(EditorCommand::Undo);
    require(probes[0]->items.values.empty() && !probes[0]->target.id, "reference undo failed");
    command(EditorCommand::Redo);
    command(EditorCommand::Redo);
    require(probes[0]->target.id == restoredChild && probes[0]->items.values.size() == 3 &&
                std::get<ObjectRef>(probes[0]->items.values[1]).id == restoredChild &&
                !std::get<ObjectRef>(probes[0]->items.values[2]).id, "stale reference in redo");
    require(editor.edit_inspector_value("enabled:" + std::to_string(probes[0]->id()), false),
            "instance disable failed");
    require(owner().remove_component(*probes[0]), "could not remove instance");
    probes[1]->set_enabled(false);
    command(EditorCommand::Undo);
    require(!probes[1]->enabled(), "old edit redirected to sibling after removal");

    auto *tags = owner().add_component<components::TagComponent>();
    require(tags != nullptr, "tag fixture missing");
    const auto tagField = std::to_string(tags->id()) + ":tags";
    require(!editor.edit_inspector_list_item(tagField, 0, std::nullopt) &&
                !editor.edit_inspector_list_item(tagField, 1, std::string("missing")) &&
                editor.edit_inspector_list_item(tagField, 0, std::string("enemy")) &&
                editor.edit_inspector_list_item(tagField, 1, std::string("boss")) &&
                editor.edit_inspector_list_item(tagField, 0, std::string("elite")) &&
                !editor.edit_inspector_list_item(tagField, 0, std::string("boss")) &&
                !editor.edit_inspector_list_item(tagField, 0, ObjectRef{}) &&
                tags->tags() == std::vector<std::string>{"elite", "boss"},
            "tag insertion, replacement or duplicate rejection failed");
    require(editor.edit_inspector_list_item(tagField, 0, std::nullopt) &&
                editor.edit_inspector_list_item(tagField, 0, std::nullopt) &&
                tags->tags().empty(), "tag removal down to an empty list failed");
    command(EditorCommand::Undo);
    require(tags->tags() == std::vector<std::string>{"boss"}, "tag removal undo failed");
    command(EditorCommand::Redo);
    require(tags->tags().empty(), "tag removal redo failed");

    auto *a = owner().add_component<components::AudioSourceComponent>();
    auto *b = owner().add_component<components::AudioSourceComponent>();
    require(a && b, "audio sources missing");
    model.select_object(owner().id());
    model.set_audio_transport_state(a->id(), "Playing");
    model.sync(world, {{b->id(), EditorAudioTransport{"Paused", 2, 6, true, true}}});
    require(field(std::to_string(a->id()) + ":audioTransport").value == "Playing" &&
                field(std::to_string(b->id()) + ":audioTransport").value == "Paused" &&
                field(std::to_string(b->id()) + ":audioTimeline").value == "2.00 / 6.00 s",
            "audio transport state leaked between sources");
    a->clipPath = "audio/steps.wav";
    b->clipPath = "audio/dialog.wav";
    const auto remove = [&](ComponentId id) {
        editor.execute_command(EditorCommand::RemoveComponent, std::to_string(id), world);
    };
    auto *foreign = owner().children().front()->add_component<components::AudioSourceComponent>();
    remove(owner().transform_component()->id());
    remove(foreign->id());
    require(owner().transform_component() && owner().children().front()->has_component<components::AudioSourceComponent>(),
            "removal accepted a required or foreign instance");
    remove(a->id());
    require(owner().get_component<components::AudioSourceComponent>() == b, "removed the wrong instance");
    command(EditorCommand::Undo);
    const auto restored = owner().get_components<components::AudioSourceComponent>();
    require(restored.size() == 2 && restored[0]->clipPath == "audio/steps.wav" &&
                restored[1]->clipPath == "audio/dialog.wav", "component removal undo lost order");
    command(EditorCommand::Redo);
    require(owner().get_components<components::AudioSourceComponent>().size() == 1 &&
                owner().get_component<components::AudioSourceComponent>()->clipPath == "audio/dialog.wav",
            "component removal redo lost the remaining instance");
}
}
int main(int argc,char**) {
    try {
        multiple_instance_edits();
        std::mt19937 random(0x58a3);std::uniform_real_distribution<float> angle(-720,720);
        for(int i=0;i<12000;++i)rotation_roundtrip({angle(random),angle(random),angle(random)});
        for(float y:{-90.001f,-90.0f,-89.999f,89.999f,90.0f,90.001f})
            for(float x:{-179.0f,-42.0f,0.0f,78.0f,180.0f})rotation_roundtrip({x,y,37});
        World world;auto& parent=world.create_object("Parent");auto& child=parent.create_child("Child");
        auto* p=parent.get_component<components::TransformComponent>();auto* c=child.get_component<components::TransformComponent>();
        p->set_position({10,0,0});c->set_position({1,2,3});world.refresh_transforms();
        require(near(math::TransformPoint(c->world_matrix(),{}),{11,2,3}),"parent transform not composed");
        p->local.position={20,0,0};world.refresh_transforms();
        require(near(math::TransformPoint(c->world_matrix(),{}),{21,2,3}),"direct legacy write left stale child cache");
        require(c->set_scale({-1,0,2}),"finite mirrored or zero scale rejected");
        const auto before=c->local;
        const float invalid=std::numeric_limits<float>::quiet_NaN();
        require(!c->set_position({invalid,2,3})&&!c->set_rotation({0,0,0,0})&&!c->set_euler_degrees({0,invalid,0}),"invalid transform accepted");
        auto bad=before;bad.scale.x=invalid;bad.position.x=99;
        require(!c->set_local_transform(bad)&&near(c->local.position,before.position),"invalid transform was partially applied");
        require(c->set_euler_degrees({450,-35,721})&&near(c->euler_degrees(),{450,-35,721}),"editor winding was lost");
        const auto orientation=c->local.rotation;c->set_rotation({-orientation.x,-orientation.y,-orientation.z,-orientation.w});
        require(near(c->euler_degrees(),{450,-35,721}),"equivalent quaternion sign reset editor winding");
        EditorUiModel model;model.select_object(child.id());model.sync(world);
        bool rotationFound=false;
        for(const auto& f:model.inspector_fields())if(f.componentName=="Transform"&&f.presentation==PropertyPresentation::EulerDegrees) {
            rotationFound=true;require(f.type==PropertyType::Quaternion&&std::holds_alternative<math::Vec3>(f.data),"rotation presentation must be a typed Euler vector");
        }
        require(rotationFound,"Transform group metadata missing");
        EditorDocument saved;std::string error,json;
        require(EditorDocument::capture(world,child.id(),saved,error)&&saved.to_json(json,error),"document capture failed");
        World loaded;ObjectId selected{};require(saved.restore(loaded,selected,error),"quaternion document round-trip failed");
        const auto* restored=loaded.find_object(child.id())->get_component<components::TransformComponent>();
        require(near(math::Rotate(c->local.rotation,{1,0,0}),math::Rotate(restored->local.rotation,{1,0,0})),"serialized rotation changed");

        World edited;EditorLayer editor;
        editor.execute_command(EditorCommand::CreateEmpty,{},edited);
        auto pose=[&]{auto* object=edited.find_object(editor.layout().selectedObject);require(object!=nullptr,"edited selection disappeared");return object->get_component<components::TransformComponent>();};
        const auto field=std::to_string(pose()->id())+":position";
        require(editor.begin_inspector_edit(field),"typed edit did not start");
        for(int i=1;i<=40;++i)require(editor.edit_inspector_value(field,math::Vec3{float(i),2,3}),"live axis edit failed");
        editor.finish_inspector_edit();
        require(near(pose()->local.position,{40,2,3}),"live value not committed");
        editor.execute_command(EditorCommand::Undo,{},edited);
        require(near(pose()->local.position,{}),"one gesture did not undo atomically");
        editor.execute_command(EditorCommand::Redo,{},edited);
        require(near(pose()->local.position,{40,2,3}),"redo lost vector axes");
        const auto currentField=std::to_string(pose()->id())+":position";
        require(editor.begin_inspector_edit(currentField)&&editor.edit_inspector_value(currentField,math::Vec3{77,2,3}),"cancel edit did not start");
        editor.finish_inspector_edit(true);
        require(near(pose()->local.position,{40,2,3}),"Escape did not restore previous vector");
        require(!editor.edit_inspector_value(currentField,std::string("1 2 3"))&&!editor.edit_inspector_value(currentField,math::Vec3{invalid,0,0}),"invalid typed edit accepted");
        editor.execute_command(EditorCommand::Undo,{},edited);
        require(near(pose()->local.position,{}),"cancel created an undo entry");
        // Structural undo replaces object/component IDs. Older property history
        // must resolve against the restored hierarchy rather than stale IDs.
        editor.execute_command(EditorCommand::Redo,{},edited);
        editor.execute_command(EditorCommand::CreateChild,{},edited);
        editor.execute_command(EditorCommand::Undo,{},edited);
        editor.execute_command(EditorCommand::Undo,{},edited);
        require(near(pose()->local.position,{}),"property history broke across structural undo");
        pose()->game_object().enable_ecs();
        struct RenderPayload{int handle;};
        edited.ecs().emplace<RenderPayload>(pose()->game_object().ecs_entity(),RenderPayload{71});
        const auto ecsField=std::to_string(pose()->id())+":position";
        require(editor.edit_inspector_value(ecsField,math::Vec3{9,8,7}),"ECS-owned object property edit was blocked by scene serialization");
        editor.execute_command(EditorCommand::Undo,{},edited);
        require(near(pose()->local.position,{})&&edited.ecs().get<RenderPayload>(pose()->game_object().ecs_entity()).handle==71,"property undo discarded ECS rendering data");
        require(editor.edit_inspector_value(ecsField,math::Vec3{4,5,6}),"external lifetime fixture edit failed");
        pose()->game_object().destroy();
        auto& replacement=edited.create_object("Replacement");
        replacement.get_component<components::TransformComponent>()->set_position({8,8,8});
        editor.execute_command(EditorCommand::Undo,{},edited);
        require(near(replacement.get_component<components::TransformComponent>()->local.position,{8,8,8}),"stale property history edited a replacement object");
        std::cout<<"Typed inspector, quaternion persistence, Euler XYZ, parent caches and transactional undo passed\n";
        if(argc>1) {
            constexpr int count=1000000;float checksum=0;
            const auto start=std::chrono::steady_clock::now();
            for(int i=0;i<count;++i){const auto v=math::ToEulerXYZ(math::FromEulerXYZ({i*0.00001f,0.3f,0.7f}));checksum+=v.x;}
            const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
            std::cout<<"Scalar Euler conversions: "<<count/seconds<<" pairs/s, "<<seconds<<" s, checksum="<<checksum<<"\n";
        }
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}

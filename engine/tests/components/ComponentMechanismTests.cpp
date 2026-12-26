#include "shinkou/components/GameComponents.h"
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Track final : Component {
    static constexpr bool allowMultiple = true;
    unsigned ticks{}, enables{}, disables{};
    ComponentId removeDuringUpdate{};
    bool addDuringUpdate{}, addDuringDisable{};
    std::string_view type_name() const noexcept override { return "Track"; }
    void on_enable() override { ++enables; }
    void on_disable() override {
        ++disables;
        if (std::exchange(addDuringDisable, false))
            game_object().add_component<Track>();
    }
    void on_update(Seconds) override {
        ++ticks;
        if (removeDuringUpdate)
            game_object().remove_component(std::exchange(removeDuringUpdate, 0));
        if (std::exchange(addDuringUpdate, false))
            game_object().add_component<Track>();
    }
};

struct RemoveOnAttach final : Component {
    void on_attach() override { game_object().remove_component(*this); }
};

struct DestroyProbe final : Component {
    bool *blocked{};
    void on_destroy_requested() override {
        auto &owner = game_object();
        *blocked = !owner.add_component<Track>() && !owner.remove_component<Track>();
    }
};

void ordered_instances(ObjectStorage storage) {
    World w;
    CHECK(w.register_component_type<Track>("Track"));
    CHECK(w.register_component_type<Track>("Alias"));
    CHECK(w.allows_multiple("Track") && w.allows_multiple("Alias"));
    CHECK(w.allows_multiple("AudioSource") && !w.allows_multiple("Missing"));
    CHECK(!w.allows_multiple("Transform") && !w.allows_multiple("RigidBody"));
    auto &owner = w.create_object("owner", storage);
    auto &other = owner.create_child("other");
    CHECK(!owner.add_component("Transform"));
    CHECK(!owner.remove_component<TransformComponent>() && owner.transform_component());
    CHECK(!owner.add_component<RemoveOnAttach>() && w.component_count() == 2);
    auto *a = owner.add_component<Track>();
    auto *b = dynamic_cast<Track *>(owner.add_component("Alias"));
    auto *c = dynamic_cast<Track *>(owner.add_component("Track"));
    CHECK(a && b && c && b->registered_type_name() == "Alias");
    CHECK(&owner.get_or_add_component<Track>() == a && owner.get_ecs_component<Track>() == a);
    CHECK(owner.get_components<Track>() == std::vector<Track *>({a, b, c}));
    const auto ha = a->handle(), hb = b->handle(), hc = c->handle();
    CHECK(!other.remove_component(*b) && !other.remove_component(b->id()));
    b->set_enabled(false);
    w.update(.1f);
    CHECK(a->ticks == 1 && !b->ticks && c->ticks == 1);
    CHECK(owner.set_storage(storage == ObjectStorage::Ecs ? ObjectStorage::Regular : ObjectStorage::Ecs));
    CHECK(b->storage() == owner.storage() && c->storage() == owner.storage());
    CHECK(owner.remove_component(hb.id) && !hb && !owner.remove_component(hb.id));
    CHECK(ha && hc && owner.get_components<Track>() == std::vector<Track *>({a, c}));
    CHECK(owner.remove_component(*c));
    auto *d = owner.add_component<Track>();
    CHECK(!hc && owner.remove_component<Track>() && !ha && owner.get_component<Track>() == d);
    const auto &view = owner;
    CHECK(view.get_components<Track>() == std::vector<const Track *>({d}));
    auto *e = owner.add_component<Track>();
    auto *f = owner.add_component<Track>();
    e->removeDuringUpdate = d->id();
    e->addDuringUpdate = true;
    w.update(.1f);
    auto tracks = owner.get_components<Track>();
    CHECK(tracks.size() == 3 && tracks[0] == e && tracks[1] == f);
    CHECK(e->ticks == 1 && f->ticks == 1 && !tracks[2]->ticks);
    e->addDuringDisable = true;
    owner.set_active(false);
    CHECK(e->disables == 1 && f->disables == 1 && tracks[2]->disables == 1);
    owner.set_active(true);
    w.update(.1f);
    std::size_t count = 0;
    w.each_component<Track>([&](Track &item) {
        CHECK(item.is_active_and_enabled() && item.enables == item.disables + 1 && item.ticks);
        ++count;
    });
    CHECK(count == 4 && f->ticks == 2);
    const auto live = f->handle();
    bool blocked = false;
    owner.add_component<DestroyProbe>()->blocked = &blocked;
    owner.destroy();
    CHECK(blocked && !live && w.component_count() == 0);
}

void properties() {
    PropertyBuilder builder;
    std::vector<std::int32_t> items{4, 5};
    builder.add_list("samples", &items);
    enum class State : std::int8_t { Reverse = -1, Pause, Play };
    auto mode = State::Play;
    builder.add_enum("state", &mode, {{-1, "Reverse"}, {0, "Pause"}, {1, "Play"}});
    std::string uri;
    builder.add_asset("asset", &uri);
    Color tint;
    math::Vec4 uv{};
    builder.add("tint", &tint);
    builder.add("uv", &uv);
    auto p = builder.take();
    CHECK(p[0].type == PropertyType::Array && p[1].enumOptions[1].label == "Pause");
    CHECK(!p[0].set(PropertyArray{{std::int64_t{7}, INT64_MAX}}) && items[0] == 4);
    CHECK(!p[0].set(PropertyArray{{std::int64_t{7}, true}}) && items[1] == 5);
    CHECK(p[0].set(PropertyArray{{std::int64_t{-2}}}) && items == std::vector<std::int32_t>{-2});
    CHECK(std::get<PropertyArray>(p[0].get()).values.size() == 1);
    CHECK(!p[1].set(EnumValue{5}) && mode == State::Play);
    CHECK(p[1].set(EnumValue{-1}) && mode == State::Reverse);
    CHECK(p[1].set(std::uint64_t{0}) && mode == State::Pause);
    CHECK(p[2].set(std::string("legacy")) && !p[2].set(AssetRef{std::string("bad\0id", 6)}));
    CHECK(uri == "legacy" && p[2].set(AssetRef{"project://clip"}) && uri == "project://clip");
    CHECK(p[3].type == PropertyType::Color && p[4].type == PropertyType::Vec4);
    const auto inf = std::numeric_limits<float>::infinity();
    CHECK(p[3].set(Color{2, 0, 1, .5f}) && !p[3].set(Color{inf, 0, 1, 1}) && tint.r == 2);
    CHECK(!p[4].set(math::Vec4{0, 0, inf, 0}) && !valid_property_value(math::Quat{0, 0, 0, 0}));
    CHECK(!valid_property_value(PropertyArray{{std::monostate{}}}));
    World w;
    auto &object = w.create_object("actor");
    auto *tags = object.add_component<TagComponent>();
    CHECK(tags->set_property("tags", PropertyArray{{std::string("actor"), std::string("unit")}}));
    CHECK(!tags->set_property("tags", PropertyArray{{std::string("a"), std::string("a")}}));
    CHECK(tags->has("actor") && tags->has("unit") && !tags->has("a"));
    auto *follow = object.add_component<FollowComponent>();
    auto &target = w.create_object("target");
    CHECK(follow->set_property("target", ObjectRef{target.id()}));
    CHECK(!follow->set_property("target", ObjectRef{object.id()}) && follow->target_id() == target.id());
    CHECK(follow->set_property("target", ObjectRef{}) && !follow->target_id());
}
} // namespace

int main() {
    try {
        ordered_instances(shinkou::ObjectStorage::Regular);
        ordered_instances(shinkou::ObjectStorage::Ecs);
        properties();
        std::cout << "Component mechanism tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

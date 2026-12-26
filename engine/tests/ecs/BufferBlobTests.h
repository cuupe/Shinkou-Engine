#pragma once

#include "shinkou/ecs/BlobAsset.h"
#include "shinkou/ecs/CommandBuffer.h"
#include "shinkou/ecs/DynamicBuffer.h"

#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

inline void run_buffer_blob_tests() {
    using Buffer = shinkou::ecs::DynamicBuffer<int, 2>;
    using Blob = shinkou::ecs::BlobAsset<std::vector<int>>;
    static_assert(std::is_same_v<decltype(*std::declval<Blob &>()), const std::vector<int> &>);
    static_assert(std::is_same_v<decltype(std::declval<Blob &>().get()), const std::vector<int> *>);
    const auto check = [](bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    };

    shinkou::ecs::EntityStore store;
    shinkou::Entity ids[3];
    store.create_batch(store.archetype<Buffer, Blob>(), ids, 3);
    auto &first = store.get<Buffer>(ids[0]);
    check(first.empty() && first.capacity() == 2 && !store.get<Blob>(ids[0]),
          "invalid buffer or blob defaults");
    const auto version = store.structure_version();
    auto *local = first.data();
    first.push_back(11);
    first.emplace_back(12);
    check(first.data() == local && first.size() == 2, "short buffer allocated");
    first.pop_back();
    first.resize(2);
    check(first[1] == 0, "resize exposed stale inline data");
    first.push_back(first[0]);
    check(first.data() != local && first[2] == 11, "self-referencing append on spill");
    auto *external = first.data();
    first.clear();
    first.push_back(7);
    check(first.data() == external, "clear discarded heap capacity");
    auto &last = store.get<Buffer>(ids[2]);
    last = Buffer{1, 2};
    last.resize(32);
    auto *swapped = last.data();
    check(last[1] == 2 && last[31] == 0 && store.structure_version() == version,
          "buffer growth changed the archetype or lost data");

    auto asset = Blob::create(std::vector<int>{31, 41});
    const auto *identity = asset.get();
    store.set(ids[0], asset);
    store.set(ids[2], asset);
    asset.reset();
    struct Extra {
        int value{};
    };
    store.emplace<Extra>(ids[0]); // Migrate the first slot, swap the last into its place.
    check(store.get<Buffer>(ids[0])[0] == 7 && store.get<Buffer>(ids[2])[1] == 2,
          "migration or swap-back corrupted dynamic buffers");
    if constexpr (std::is_nothrow_move_constructible_v<Buffer>)
        check(store.get<Buffer>(ids[0]).data() == external &&
                  store.get<Buffer>(ids[2]).data() == swapped,
              "migration or swap-back deep-copied dynamic buffers");
    check(store.get<Blob>(ids[0]).get() == identity && store.get<Blob>(ids[2]).get() == identity,
          "migration lost shared blob identity");
    store.remove<Blob>(ids[0]);
    check(store.get<Blob>(ids[2])->at(1) == 41, "removing a blob invalidated another owner");

    shinkou::ecs::CommandBuffer commands(store);
    const auto checkpoint = store.change_version();
    commands.set_component(ids[1], store.get<const Buffer>(ids[2]));
    commands.set_component(ids[1], store.get<const Blob>(ids[2]));
    check(store.change_version() == checkpoint, "read-only buffer or blob access dirtied storage");
    store.get<Buffer>(ids[2])[1] = -1;
    check(store.change_version() > checkpoint, "buffer mutation invisible to change filters");
    commands.playback();
    check(store.get<Buffer>(ids[1])[1] == 2 && store.get<Blob>(ids[1]).get() == identity,
          "commands must snapshot buffers and share blobs");

    using Owner = std::shared_ptr<const int>;
    using Owners = shinkou::ecs::DynamicBuffer<Owner>;
    using Resource = shinkou::ecs::BlobAsset<Owner>;
    std::weak_ptr<const int> token;
    {
        auto owner = std::make_shared<int>(9);
        token = owner;
        store.emplace<Owners>(ids[0]).push_back(owner);
        store.emplace<Resource>(ids[1], Resource::create(owner));
    }
    check(token.use_count() == 2, "buffer or blob dangling after external release");
    store.get<Owners>(ids[0]).clear();
    check(token.use_count() == 1, "buffer clear leaked element ownership");
    store.clear();
    check(token.expired(), "store clear leaked the last blob reference");
}

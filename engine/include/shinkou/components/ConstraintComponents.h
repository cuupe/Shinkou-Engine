#pragma once

#include "shinkou/GameObject.h"

namespace shinkou::components {

// Parent-space TRS constraint. No reparenting, no hierarchy mutation.
// The start-of-frame world pose is the reference for both targets and parents.
class ParentConstraintComponent final : public Component {
  public:
    ObjectRef target{}, secondary{};
    math::Transform offset{}, secondaryOffset{};
    float mix{}, halfLife{}; // 0 = primary only, 1 = secondary only
    bool copyPosition{true}, copyRotation{true}, copyScale{false};

    std::string_view type_name() const noexcept override { return "ParentConstraint"; }
    // keepWorld captures the last refreshed offset. Rejects non-TRS offsets.
    bool bind(const GameObject &source, bool keepWorld = true) noexcept;
    bool bind_secondary(const GameObject &source, bool keepWorld = true) noexcept;

  protected:
    void define_properties(PropertyBuilder &) override;
    void on_update(Seconds dt) override;
};

class BillboardComponent final : public Component {
  public:
    enum class Mode : std::uint8_t { Spherical, Cylindrical, ScreenAligned };
    ObjectRef camera{}; // null selects the highest priority active scene Camera
    Mode mode{Mode::Spherical};
    math::Vec3 up{0, 1, 0}; // world up or cylinder axis
    float halfLife{};
    bool flip{}; // use -Z as front

    std::string_view type_name() const noexcept override { return "Billboard"; }

  protected:
    void define_properties(PropertyBuilder &) override;
};

void register_constraint_components(World &);
// Called once by World before flushing authored transforms.
void update_billboards(World &, Seconds dt) noexcept;
} // namespace shinkou::components

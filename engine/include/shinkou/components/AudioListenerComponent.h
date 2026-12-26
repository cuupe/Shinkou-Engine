#pragma once

#include "shinkou/GameObject.h"

namespace shinkou::components {

// The highest priority active listener wins. Equal priorities prefer the
// earliest attached component. A target supplies orientation only, allowing
// the listener to stay on the player while facing with a camera rig.
class AudioListenerComponent final : public Component {
  public:
    std::int32_t priority{};
    ObjectRef orientationTarget{};

    std::string_view type_name() const noexcept override {
        return "AudioListener";
    }

  protected:
    void define_properties(PropertyBuilder &builder) override {
        builder.add("priority", &priority);
        builder.add("orientationTarget", &orientationTarget);
    }
};

} // namespace shinkou::components

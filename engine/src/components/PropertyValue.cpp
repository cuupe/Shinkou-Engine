#include "shinkou/GameObject.h"

namespace shinkou {
namespace {
struct Validate {
    template <class T> bool operator()(const T &) const noexcept { return true; }
    bool operator()(std::monostate) const noexcept { return false; }
    bool operator()(double n) const noexcept { return std::isfinite(n); }
    bool operator()(math::Vec2 v) const noexcept {
        return math::IsFinite(v.x) && math::IsFinite(v.y);
    }
    bool operator()(math::Vec3 v) const noexcept {
        return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z);
    }
    bool operator()(math::Vec4 v) const noexcept {
        return math::IsFinite(v.x) && math::IsFinite(v.y) && math::IsFinite(v.z) && math::IsFinite(v.w);
    }
    bool operator()(math::Quat q) const noexcept {
        const auto length2 = math::LengthSquared(q);
        return math::IsFinite(length2) && length2 > math::Epsilon * math::Epsilon;
    }
    bool operator()(const math::Transform &t) const noexcept {
        return (*this)(t.position) && (*this)(t.rotation) && (*this)(t.scale);
    }
    bool operator()(Color c) const noexcept { return (*this)(math::Vec4{c.r, c.g, c.b, c.a}); }
    bool operator()(const AssetRef &asset) const noexcept {
        return asset.uri.find('\0') == std::string::npos;
    }
    bool operator()(const PropertyArray &array) const noexcept {
        if (array.values.size() > MaxPropertyArraySize)
            return false;
        for (const auto &element : array.values)
            if (element.valueless_by_exception() || !std::visit(*this, element))
                return false;
        return true;
    }
};
} // namespace

bool valid_property_value(const PropertyValue &value) noexcept {
    return !value.valueless_by_exception() && std::visit(Validate{}, value);
}

PropertyValue property_from_element(const PropertyElement &element) {
    return std::visit([](const auto &item) -> PropertyValue { return item; }, element);
}

PropertyElement property_to_element(const PropertyValue &value) {
    return std::visit([](const auto &item) -> PropertyElement {
        if constexpr (std::is_same_v<std::decay_t<decltype(item)>, PropertyArray>)
            return {};
        else
            return item;
    }, value);
}

void PropertyBuilder::add_asset(std::string name, std::string *uri, PropertyFlags flags) {
    if (!uri)
        return;
    add_custom(std::move(name), PropertyType::AssetRef, [uri] { return PropertyValue{AssetRef{*uri}}; },
               [uri](const PropertyValue &value) {
                   const auto *asset = std::get_if<AssetRef>(&value);
                   const auto *text = asset ? &asset->uri : std::get_if<std::string>(&value);
                   if (!text || text->find('\0') != std::string::npos)
                       return false;
                   *uri = *text;
                   return true;
               }, flags);
}
} // namespace shinkou

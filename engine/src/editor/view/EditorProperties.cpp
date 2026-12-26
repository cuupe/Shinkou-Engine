#include "EditorFormat.h"
#include "EditorView.h"
#include "shinkou/ui/Components.h"

namespace shinkou::editor {
void EditorView::inspector_number(Box value, const EditorInspectorField &f) {
    const auto n = std::get<double>(f.data);
    const auto id = "field:" + f.id;
    auto input = value;
    if (f.maximum > f.minimum && value.width >= 90 && f.step > 0) {
        const auto entry = std::clamp(value.width * .40f, 50.f, 85.f);
        Box track{value.x, value.y, value.width - entry - 6, row};
        const auto t = float(std::clamp((n - f.minimum) / (f.maximum - f.minimum), 0., 1.));
        const auto mid = track.y + track.height / 2;
        const auto span = track.width - 10;
        const auto pos = track.x + 5 + span * t;
        const auto key = "slider:" + f.id;
        canvas.rect({track.x + 5, mid - 2, span, 4}, c.window, 2);
        if (t > 0)
            canvas.rect({track.x + 5, mid - 2, span * t, 4}, c.accent, 2);
        canvas.rect({pos - 4, mid - 6, 8, 12},
                    track.contains(mouse) || pressed == key ? c.fg : c.accent, 3);
        ranges.emplace(key, RangeEdit{track, f.id, f.minimum, f.maximum, f.step, inspected});
        control(track, key, {});
        if (qaEnabled)
            qa["slider:" + f.componentName + ":" + f.label] = track;
        input.x = track.right() + 6;
        input.width = entry;
    }
    if (qaEnabled)
        qa["value:" + f.componentName + ":" + f.label] = input;
    field(input, id, detail::number(n), [this, owner = inspected, id = f.id](std::string value) {
        PropertyValue parsed;
        return owner == e.layout_.selectedObject &&
               parse_property_text(PropertyType::Number, value, parsed) &&
               e.edit_inspector_value(id, parsed);
    });
}
void EditorView::range_input() {
    if (!activeRange)
        return;
    const auto &a = *activeRange;
    if (a.owner != e.layout_.selectedObject) {
        activeRange.reset();
        e.finish_inspector_edit(true);
        return;
    }
    double t = std::clamp(double(mouse.x - a.rect.x - 5) / (a.rect.width - 10), 0., 1.);
    e.edit_inspector_value(
        a.id, ui::Slider::quantize(a.low + t * (a.high - a.low), a.low, a.high, a.step));
}
void EditorView::inspector_choices(Box r, const EditorInspectorField &f) {
    const auto &items = *f.choices;
    const auto found =
        std::find_if(items.begin(), items.end(), [&](const auto &a) { return a.value == f.value; });
    const size_t index = found == items.end() ? 0 : size_t(found - items.begin());
    const bool active = choiceField == f.id;
    canvas.rect(r, c.window, 3);
    if (active || r.contains(mouse) || c.window == c.panel)
        canvas.border(r, active ? c.accent : c.line, 1 / scale);
    text({r.x + 6, r.y, r.width - 24, r.height}, found == items.end() ? f.value : tr(found->label),
         c.fg);
    const float x = r.right() - 12, y = r.y + row * .5f;
    canvas.line({x - 4, y - 2}, {x, y + 2}, c.dim, 1.4f);
    canvas.line({x, y + 2}, {x + 4, y - 2}, c.dim, 1.4f);
    if (qaEnabled)
        qa["choice:" + f.componentName + ":" + f.label] = r;
    control(r, "field:" + f.id, [this, index, id = f.id, items = f.choices](World &) {
        choiceField = id;
        colorPalette = false;
        choiceList = items;
        choiceIndex = index;
        scroll["choice"].offset = float(index > 2 ? index - 2 : 0) * row;
    });
}
void EditorView::choose(std::size_t index) {
    if (choiceList && index < choiceList->size() && !choiceField.empty() &&
        inspected == e.layout_.selectedObject) {
        const auto &v = (*choiceList)[index].value;
        const auto &fields = e.uiModel_.inspector_fields();
        const auto field = std::find_if(fields.begin(), fields.end(),
                                        [&](const auto &f) { return f.id == choiceField; });
        PropertyValue parsed;
        if (field != fields.end() && field->editable &&
            (colorPalette || choiceList == field->choices) &&
            parse_property_text(colorPalette ? PropertyType::Vec3 : field->type, v, parsed)) {
            if (const auto *color = std::get_if<shinkou::Color>(&field->data);
                color && colorPalette) {
                const auto rgb = std::get<math::Vec3>(parsed);
                parsed = shinkou::Color{rgb.x, rgb.y, rgb.z, color->a};
            }
            e.edit_inspector_value(choiceField, parsed);
        }
    }
    choiceField.clear();
    choiceList.reset();
}
bool EditorView::choiceKey(EditorKey k) {
    if (choiceField.empty() || !choiceList)
        return false;
    if (k == EditorKey::Escape) {
        choiceField.clear();
        return true;
    }
    if (k == EditorKey::Enter || k == EditorKey::Tab) {
        choose(choiceIndex);
        return true;
    }
    if (k == EditorKey::Up && choiceIndex)
        --choiceIndex;
    if (k == EditorKey::Down && choiceIndex + 1 < choiceList->size())
        ++choiceIndex;
    if (k == EditorKey::Home)
        choiceIndex = 0;
    if (k == EditorKey::End)
        choiceIndex = choiceList->size() - 1;
    auto &s = scroll["choice"];
    float y = choiceIndex * row;
    s.offset = std::clamp(s.offset, std::max(0.f, y + row - s.rect.height), y);
    return true;
}
void EditorView::choices_popup(Box bounds) {
    const auto id = "field:" + choiceField;
    auto it = std::find_if(controls.begin(), controls.end(), [&](auto &c) { return c.id == id; });
    if (it == controls.end() || showCommands || !choiceList || choiceList->empty()) {
        choiceField.clear();
        return;
    }
    const auto b = it->rect;
    const auto width = std::min(bounds.width, std::max(188.f, b.width));
    const auto height = std::min({bounds.height, 8 * row, choiceList->size() * row});
    const auto y =
        b.bottom() + height < bounds.height ? b.bottom() + 2 : std::max(0.f, b.y - height - 2);
    Box r{std::clamp(b.right() - width, 0.f, bounds.width - width), y, width, height};
    const auto old = clip;
    clip = bounds;
    control(bounds, "choice.dismiss", [this](World &) { choiceField.clear(); });
    canvas.rect(r, c.window);
    canvas.border(r, c.line, 1 / scale);
    auto offset = scrolling("choice", r, choiceList->size() * row);
    auto visible = ui::visible_range(choiceList->size(), row, offset, height, 0);
    clip = r;
    canvas.begin_clip(r);
    for (auto j = visible.first; j < visible.last && j < choiceList->size(); ++j) {
        Box b{r.x + 2, r.y + j * row - offset, width - 4, row};
        if (j == choiceIndex || b.contains(mouse))
            canvas.rect(b, j == choiceIndex ? c.selected : c.raised, 2);
        float indent = 6;
        if (colorPalette) {
            PropertyValue parsed;
            if (parse_property_text(PropertyType::Vec3, (*choiceList)[j].value, parsed)) {
                auto rgb = std::get<math::Vec3>(parsed);
                canvas.rect({b.x + 7, b.y + (row - 14) / 2, 14, 14}, {rgb.x, rgb.y, rgb.z}, 2);
                indent = 30;
            }
        }
        text({b.x + indent, b.y, b.width - indent - 4, row}, tr((*choiceList)[j].label), c.fg);
        control(b, "choice.option:" + std::to_string(j), [this, j](World &) { choose(j); });
    }
    canvas.end_clip();
    clip = old;
}
} // namespace shinkou::editor

#include "user_interface.hpp"
#include "config.hpp"
#include "gpu_context.hpp"
#include "input_handler.hpp"
#include "layout.hpp"
#include "memory_tracker.hpp"
#include "octree.hpp"
#include "settings.hpp"

#include <algorithm>
#include <cmath>
#include <raylib.h>
#include <thread>
#include <vector>

#define RAYGUI_IMPLEMENTATION
#include <raygui.h>

namespace
{
// Cohesive light-slate raygui palette (matches the light graph viewport cleanly).
constexpr Color UI_BG_PANEL{244, 246, 249, 255};
constexpr Color UI_BG_WELL{232, 237, 243, 255};
constexpr Color UI_BORDER{196, 204, 215, 255};
constexpr Color UI_BORDER_NEUTRAL{174, 185, 200, 255};
constexpr Color UI_TEXT_PRIMARY{28, 35, 45, 255};
constexpr Color UI_TEXT_MUTED{96, 108, 124, 255};
constexpr Color UI_TEXT_DISABLED{150, 160, 174, 255};
constexpr Color UI_BG_DISABLED{236, 239, 243, 255};
constexpr Color UI_BORDER_DISABLED{210, 216, 224, 255};

constexpr Color UI_ACCENT_PRIMARY{46, 114, 204, 255};
constexpr Color UI_ACCENT_EDIT{104, 78, 186, 255};
constexpr Color UI_ACCENT_SEARCH{148, 62, 116, 255};
constexpr Color UI_ACCENT_DANGER{204, 62, 68, 255};
constexpr Color UI_ACCENT_POSITIVE{32, 138, 92, 255};
constexpr Color UI_ACCENT_WARN{198, 114, 28, 255};
constexpr Color UI_NEUTRAL{130, 130, 130, 255};

auto blend_color(const Color a, const Color b, const float t) -> Color
{
    const float u = std::clamp(t, 0.0f, 1.0f);
    return Color{
        static_cast<unsigned char>(std::lround(a.r + (b.r - a.r) * u)),
        static_cast<unsigned char>(std::lround(a.g + (b.g - a.g) * u)),
        static_cast<unsigned char>(std::lround(a.b + (b.b - a.b) * u)),
        255,
    };
}

auto is_neutral_color(const Color c) -> bool
{
    const int hi = std::max({c.r, c.g, c.b});
    const int lo = std::min({c.r, c.g, c.b});
    return (hi - lo) <= 18;
}

auto is_dark_color(const Color c) -> bool
{
    const float lum = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
    return lum < 150.0f;
}

// Draws a thin consistent scrollbar track + thumb along the right edge of any scrollable pane.
auto draw_scrollbar(const int right_edge, const int top, const int viewport_height,
                    const int content_height, const float scroll) -> void
{
    const int max_scroll = content_height - viewport_height;
    if (max_scroll <= 0 || viewport_height <= 0 || content_height <= 0) {
        return;
    }

    const float track_h = static_cast<float>(viewport_height);
    const float thumb_h =
        std::max(22.0f, track_h * static_cast<float>(viewport_height) / content_height);
    const float thumb_y = static_cast<float>(top) +
        (track_h - thumb_h) * std::clamp(scroll / static_cast<float>(max_scroll), 0.0f, 1.0f);
    constexpr int width = 4;
    const int x = right_edge - width;
    DrawRectangle(x, top, width, viewport_height, Fade(UI_TEXT_PRIMARY, 0.08f));
    DrawRectangle(x, static_cast<int>(thumb_y), width, static_cast<int>(thumb_h),
                  Fade(UI_TEXT_PRIMARY, 0.36f));
}

// Draws text with simple word wrapping and returns the y coordinate below the last line.
auto draw_wrapped_text(const std::string& text, const int x, int y, const int max_width,
                       const Color color, const int font_size, const int hanging_indent = 0) -> int
{
    if (max_width <= 0) {
        return y;
    }

    const float spacing = static_cast<float>(GuiGetStyle(DEFAULT, TEXT_SPACING));
    const float line_height = static_cast<float>(font_size + 4);
    const auto text_width = [&](const std::string& value)
    {
        return MeasureTextEx(GuiGetFont(), value.c_str(), static_cast<float>(font_size), spacing).x;
    };

    size_t paragraph_start = 0;
    while (paragraph_start <= text.size()) {
        const size_t paragraph_end = text.find('\n', paragraph_start);
        const std::string paragraph =
            text.substr(paragraph_start,
                        paragraph_end == std::string::npos ? std::string::npos
                                                           : paragraph_end - paragraph_start);
        paragraph_start = paragraph_end == std::string::npos ? text.size() + 1 : paragraph_end + 1;

        if (paragraph.empty()) {
            y += static_cast<int>(line_height);
            continue;
        }

        bool first_line = true;
        std::string line;
        size_t word_start = 0;
        while (word_start <= paragraph.size()) {
            const size_t word_end = paragraph.find(' ', word_start);
            const std::string word = paragraph.substr(
                word_start,
                word_end == std::string::npos ? std::string::npos : word_end - word_start);
            word_start = word_end == std::string::npos ? paragraph.size() + 1 : word_end + 1;

            const std::string candidate = line.empty() ? word : line + " " + word;
            if (!line.empty() &&
                text_width(candidate) >
                    static_cast<float>(max_width) - (first_line ? 0.0f : hanging_indent)) {
                DrawTextEx(GuiGetFont(), line.c_str(),
                           Vector2{static_cast<float>(x + (first_line ? 0 : hanging_indent)),
                                   static_cast<float>(y)},
                           static_cast<float>(font_size), spacing, color);
                y += static_cast<int>(line_height);
                first_line = false;
                line = word;
            } else {
                line = candidate;
            }
        }

        if (!line.empty()) {
            DrawTextEx(GuiGetFont(), line.c_str(),
                       Vector2{static_cast<float>(x + (first_line ? 0 : hanging_indent)),
                               static_cast<float>(y)},
                       static_cast<float>(font_size), spacing, color);
            y += static_cast<int>(line_height);
        }
    }

    return y;
}
} // namespace

auto user_interface::grid::update_bounds(const int _x, const int _y, const int _width,
                                         const int _height, const int _columns, const int _rows)
    -> void
{
    x = _x;
    y = _y;
    width = _width;
    height = _height;
    columns = _columns;
    rows = _rows;
}

auto user_interface::grid::bounds(const int _x, const int _y, const int _width,
                                  const int _height) const -> Rectangle
{
    if (_x < 0 || _x + _width > columns || _y < 0 || _y + _height > rows) {
        throw std::invalid_argument("Grid bounds out of range");
    }

    const int cell_width = (width - padding) / columns;
    const int cell_height = (height - padding) / rows;

    return Rectangle(static_cast<float>(x + _x * cell_width + padding),
                     static_cast<float>(y + _y * cell_height + padding),
                     static_cast<float>(_width * cell_width - padding),
                     static_cast<float>(_height * cell_height - padding));
}

auto user_interface::init() -> void
{
    const Font font = LoadFontEx(FONT, FONT_SIZE, nullptr, 0);
    SetTextureFilter(font.texture, TEXTURE_FILTER_BILINEAR);
    GuiSetFont(font);

    default_style style = get_default_style();
    style.text_size = FONT_SIZE;
    style.background_color = ColorToInt(UI_BG_PANEL);
    style.line_color = ColorToInt(UI_BORDER);
    apply_color(style, UI_NEUTRAL);
    set_default_style(style);

    // Subtle crisp 1px borders across standard raygui controls.
    for (const int comp : {BUTTON, TOGGLE, SLIDER, PROGRESSBAR, CHECKBOX, VALUEBOX, TEXTBOX}) {
        GuiSetStyle(comp, BORDER_WIDTH, 1);
    }
    GuiSetStyle(SLIDER, BASE_COLOR_PRESSED, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(CHECKBOX, BORDER_COLOR_NORMAL, ColorToInt(UI_BORDER_NEUTRAL));
    GuiSetStyle(CHECKBOX, BORDER_COLOR_FOCUSED, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(CHECKBOX, BASE_COLOR_NORMAL, ColorToInt(WHITE));
    GuiSetStyle(CHECKBOX, TEXT_COLOR_NORMAL, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(CHECKBOX, TEXT_COLOR_FOCUSED, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(CHECKBOX, TEXT_COLOR_PRESSED, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(TEXTBOX, BASE_COLOR_NORMAL, ColorToInt(WHITE));
    GuiSetStyle(TEXTBOX, BASE_COLOR_PRESSED, ColorToInt(WHITE));
    GuiSetStyle(TEXTBOX, BORDER_COLOR_PRESSED, ColorToInt(UI_ACCENT_PRIMARY));
    GuiSetStyle(TEXTBOX, TEXT_COLOR_NORMAL, ColorToInt(UI_TEXT_PRIMARY));
    GuiSetStyle(TEXTBOX, TEXT_COLOR_PRESSED, ColorToInt(UI_TEXT_PRIMARY));
}

auto user_interface::apply_color(style& style, const Color color, const bool solid) -> void
{
    style.base_color_disabled = ColorToInt(UI_BG_DISABLED);
    style.border_color_disabled = ColorToInt(UI_BORDER_DISABLED);
    style.text_color_disabled = ColorToInt(UI_TEXT_DISABLED);

    if (solid) {
        const Color text = is_dark_color(color) ? WHITE : UI_TEXT_PRIMARY;
        style.base_color_normal = ColorToInt(color);
        style.base_color_focused = ColorToInt(blend_color(color, WHITE, 0.14f));
        style.base_color_pressed = ColorToInt(blend_color(color, BLACK, 0.14f));

        const Color border = blend_color(color, BLACK, 0.18f);
        style.border_color_normal = ColorToInt(border);
        style.border_color_focused = ColorToInt(border);
        style.border_color_pressed = ColorToInt(border);

        style.text_color_normal = ColorToInt(text);
        style.text_color_focused = ColorToInt(text);
        style.text_color_pressed = ColorToInt(text);
        return;
    }

    if (is_neutral_color(color)) {
        style.base_color_normal = ColorToInt(UI_BG_WELL);
        style.base_color_focused = ColorToInt(Color{218, 226, 236, 255});
        style.base_color_pressed = ColorToInt(Color{200, 212, 226, 255});

        style.border_color_normal = ColorToInt(UI_BORDER_NEUTRAL);
        style.border_color_focused = ColorToInt(UI_ACCENT_PRIMARY);
        style.border_color_pressed = ColorToInt(UI_ACCENT_PRIMARY);
    } else {
        style.base_color_normal = ColorToInt(blend_color(WHITE, color, 0.14f));
        style.base_color_focused = ColorToInt(blend_color(WHITE, color, 0.24f));
        style.base_color_pressed = ColorToInt(blend_color(WHITE, color, 0.36f));

        style.border_color_normal = ColorToInt(blend_color(UI_BORDER_NEUTRAL, color, 0.60f));
        style.border_color_focused = ColorToInt(color);
        style.border_color_pressed = ColorToInt(color);
    }

    style.text_color_normal = ColorToInt(UI_TEXT_PRIMARY);
    style.text_color_focused = ColorToInt(UI_TEXT_PRIMARY);
    style.text_color_pressed = ColorToInt(UI_TEXT_PRIMARY);
}

auto user_interface::apply_text_color(style& style, const Color color) -> void
{
    const Color resolved =
        (color.r == 0 && color.g == 0 && color.b == 0) ? UI_TEXT_PRIMARY : color;
    style.text_color_normal = ColorToInt(resolved);
    style.text_color_focused = ColorToInt(resolved);
    style.text_color_pressed = ColorToInt(resolved);
    style.text_color_disabled = ColorToInt(UI_TEXT_DISABLED);
}

auto user_interface::get_default_style() -> default_style
{
    return {{GuiGetStyle(DEFAULT, BORDER_COLOR_NORMAL), GuiGetStyle(DEFAULT, BASE_COLOR_NORMAL),
             GuiGetStyle(DEFAULT, TEXT_COLOR_NORMAL), GuiGetStyle(DEFAULT, BORDER_COLOR_FOCUSED),
             GuiGetStyle(DEFAULT, BASE_COLOR_FOCUSED), GuiGetStyle(DEFAULT, TEXT_COLOR_FOCUSED),
             GuiGetStyle(DEFAULT, BORDER_COLOR_PRESSED), GuiGetStyle(DEFAULT, BASE_COLOR_PRESSED),
             GuiGetStyle(DEFAULT, TEXT_COLOR_PRESSED), GuiGetStyle(DEFAULT, BORDER_COLOR_DISABLED),
             GuiGetStyle(DEFAULT, BASE_COLOR_DISABLED), GuiGetStyle(DEFAULT, TEXT_COLOR_DISABLED)},
            GuiGetStyle(DEFAULT, BACKGROUND_COLOR),
            GuiGetStyle(DEFAULT, LINE_COLOR),
            GuiGetStyle(DEFAULT, TEXT_SIZE),
            GuiGetStyle(DEFAULT, TEXT_SPACING),
            GuiGetStyle(DEFAULT, TEXT_LINE_SPACING),
            GuiGetStyle(DEFAULT, TEXT_ALIGNMENT_VERTICAL),
            GuiGetStyle(DEFAULT, TEXT_WRAP_MODE)};
}

auto user_interface::set_default_style(const default_style& style) -> void
{
    GuiSetStyle(DEFAULT, BORDER_COLOR_NORMAL, style.border_color_normal);
    GuiSetStyle(DEFAULT, BASE_COLOR_NORMAL, style.base_color_normal);
    GuiSetStyle(DEFAULT, TEXT_COLOR_NORMAL, style.text_color_normal);

    GuiSetStyle(DEFAULT, BORDER_COLOR_FOCUSED, style.border_color_focused);
    GuiSetStyle(DEFAULT, BASE_COLOR_FOCUSED, style.base_color_focused);
    GuiSetStyle(DEFAULT, TEXT_COLOR_FOCUSED, style.text_color_focused);

    GuiSetStyle(DEFAULT, BORDER_COLOR_PRESSED, style.border_color_pressed);
    GuiSetStyle(DEFAULT, BASE_COLOR_PRESSED, style.base_color_pressed);
    GuiSetStyle(DEFAULT, TEXT_COLOR_PRESSED, style.text_color_pressed);

    GuiSetStyle(DEFAULT, BORDER_COLOR_DISABLED, style.border_color_disabled);
    GuiSetStyle(DEFAULT, BASE_COLOR_DISABLED, style.base_color_disabled);
    GuiSetStyle(DEFAULT, TEXT_COLOR_DISABLED, style.text_color_disabled);

    GuiSetStyle(DEFAULT, BACKGROUND_COLOR, style.background_color);
    GuiSetStyle(DEFAULT, LINE_COLOR, style.line_color);

    GuiSetStyle(DEFAULT, TEXT_SIZE, style.text_size);
    GuiSetStyle(DEFAULT, TEXT_SPACING, style.text_spacing);
    GuiSetStyle(DEFAULT, TEXT_LINE_SPACING, style.text_line_spacing);
    GuiSetStyle(DEFAULT, TEXT_ALIGNMENT_VERTICAL, style.text_alignment_vertical);
    GuiSetStyle(DEFAULT, TEXT_WRAP_MODE, style.text_wrap_mode);
}

auto user_interface::get_component_style(const int component) -> component_style
{
    return {
        {GuiGetStyle(component, BORDER_COLOR_NORMAL), GuiGetStyle(component, BASE_COLOR_NORMAL),
         GuiGetStyle(component, TEXT_COLOR_NORMAL), GuiGetStyle(component, BORDER_COLOR_FOCUSED),
         GuiGetStyle(component, BASE_COLOR_FOCUSED), GuiGetStyle(component, TEXT_COLOR_FOCUSED),
         GuiGetStyle(component, BORDER_COLOR_PRESSED), GuiGetStyle(component, BASE_COLOR_PRESSED),
         GuiGetStyle(component, TEXT_COLOR_PRESSED), GuiGetStyle(component, BORDER_COLOR_DISABLED),
         GuiGetStyle(component, BASE_COLOR_DISABLED), GuiGetStyle(component, TEXT_COLOR_DISABLED)},
        GuiGetStyle(component, BORDER_WIDTH),
        GuiGetStyle(component, TEXT_PADDING),
        GuiGetStyle(component, TEXT_ALIGNMENT)};
}

auto user_interface::set_component_style(const int component, const component_style& style) -> void
{
    GuiSetStyle(component, BORDER_COLOR_NORMAL, style.border_color_normal);
    GuiSetStyle(component, BASE_COLOR_NORMAL, style.base_color_normal);
    GuiSetStyle(component, TEXT_COLOR_NORMAL, style.text_color_normal);

    GuiSetStyle(component, BORDER_COLOR_FOCUSED, style.border_color_focused);
    GuiSetStyle(component, BASE_COLOR_FOCUSED, style.base_color_focused);
    GuiSetStyle(component, TEXT_COLOR_FOCUSED, style.text_color_focused);

    GuiSetStyle(component, BORDER_COLOR_PRESSED, style.border_color_pressed);
    GuiSetStyle(component, BASE_COLOR_PRESSED, style.base_color_pressed);
    GuiSetStyle(component, TEXT_COLOR_PRESSED, style.text_color_pressed);

    GuiSetStyle(component, BORDER_COLOR_DISABLED, style.border_color_disabled);
    GuiSetStyle(component, BASE_COLOR_DISABLED, style.base_color_disabled);
    GuiSetStyle(component, TEXT_COLOR_DISABLED, style.text_color_disabled);

    GuiSetStyle(component, BORDER_WIDTH, style.border_width);
    GuiSetStyle(component, TEXT_PADDING, style.text_padding);
    GuiSetStyle(component, TEXT_ALIGNMENT, style.text_alignment);
}

auto user_interface::popup_bounds() -> Rectangle
{
    return Rectangle(static_cast<float>(GetScreenWidth()) / 2.0f - POPUP_WIDTH / 2.0f,
                     static_cast<float>(GetScreenHeight()) / 2.0f - POPUP_HEIGHT / 2.0f,
                     POPUP_WIDTH, POPUP_HEIGHT);
}

auto user_interface::draw_button(const Rectangle bounds, const std::string& label,
                                 const Color color, const bool enabled, const int font_size,
                                 const bool solid, const bool ignore_modal) const -> int
{
    const default_style original_default = get_default_style();
    const component_style original_button = get_component_style(BUTTON);

    default_style style_default = original_default;
    component_style style_button = original_button;
    style_default.text_size = font_size;
    apply_color(style_button, color, solid);
    set_default_style(style_default);
    set_component_style(BUTTON, style_button);

    const int prev_state = GuiGetState();
    const bool blocked = !enabled || (!ignore_modal && window_open());
    if (blocked) {
        GuiSetState(STATE_DISABLED);
    }
    const int pressed = GuiButton(bounds, label.c_str());
    if (blocked) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(BUTTON, original_button);

    return pressed;
}

auto user_interface::draw_menu_button(const int x, const int y, const int width, const int height,
                                      const std::string& label, const Color color,
                                      const bool enabled, const int font_size,
                                      const bool solid) const -> int
{
    const Rectangle bounds = active_grid->bounds(x, y, width, height);
    const int pressed = draw_button(bounds, label, color, enabled, font_size, solid);
    return pointer_in_active_bounds() ? pressed : 0;
}

auto user_interface::draw_toggle_slider(const Rectangle bounds, const std::string& off_label,
                                        const std::string& on_label, int* active, const Color color,
                                        const bool enabled, const int font_size) const -> int
{
    const default_style original_default = get_default_style();
    const component_style original_slider = get_component_style(SLIDER);
    const component_style original_toggle = get_component_style(TOGGLE);

    default_style style_default = original_default;
    component_style style_slider = original_slider;
    component_style style_toggle = original_toggle;
    style_default.text_size = font_size;
    apply_color(style_slider, color, false);
    apply_color(style_toggle, color, false);
    style_slider.base_color_pressed = ColorToInt(blend_color(WHITE, color, 0.30f));
    set_default_style(style_default);
    set_component_style(SLIDER, style_slider);
    set_component_style(TOGGLE, style_toggle);

    const int prev_state = GuiGetState();
    if (!enabled || window_open()) {
        GuiSetState(STATE_DISABLED);
    }
    const int pressed =
        GuiToggleSlider(bounds, std::format("{};{}", off_label, on_label).c_str(), active);
    if (!enabled || window_open()) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(SLIDER, original_slider);
    set_component_style(TOGGLE, original_toggle);

    return pressed;
}

auto user_interface::draw_menu_toggle_slider(const int x, const int y, const int width,
                                             const int height, const std::string& off_label,
                                             const std::string& on_label, int* active,
                                             const Color color, const bool enabled,
                                             const int font_size) const -> int
{
    const Rectangle bounds = active_grid->bounds(x, y, width, height);
    const int previous = *active;
    const int pressed =
        draw_toggle_slider(bounds, off_label, on_label, active, color, enabled, font_size);
    if (!pointer_in_active_bounds()) {
        *active = previous;
        return 0;
    }
    return pressed;
}

auto user_interface::draw_spinner(const Rectangle bounds, const std::string& label, int* value,
                                  const int min, const int max, const Color color,
                                  const bool enabled, const int font_size) const -> int
{
    const default_style original_default = get_default_style();
    const component_style original_valuebox = get_component_style(VALUEBOX);
    const component_style original_button = get_component_style(BUTTON);

    default_style style_default = original_default;
    component_style style_valuebox = original_valuebox;
    component_style style_button = original_button;
    style_default.text_size = font_size;
    apply_color(style_valuebox, color, false);
    apply_color(style_button, color, false);
    set_default_style(style_default);
    set_component_style(VALUEBOX, style_valuebox);
    set_component_style(BUTTON, style_button);

    const int prev_state = GuiGetState();
    if (!enabled || window_open()) {
        GuiSetState(STATE_DISABLED);
    }
    const int pressed = GuiSpinner(bounds, "", label.c_str(), value, min, max, false);
    if (!enabled || window_open()) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(VALUEBOX, original_valuebox);
    set_component_style(BUTTON, original_button);

    return pressed;
}

auto user_interface::draw_menu_spinner(const int x, const int y, const int width, const int height,
                                       const std::string& label, int* value, const int min,
                                       const int max, const Color color, const bool enabled,
                                       const int font_size) const -> int
{
    const Rectangle bounds = active_grid->bounds(x, y, width, height);
    const int previous = *value;
    const int result = draw_spinner(bounds, label, value, min, max, color, enabled, font_size);
    if (!pointer_in_active_bounds()) {
        *value = previous;
        return previous;
    }
    return result;
}

auto user_interface::draw_slider(const Rectangle bounds, const std::string& label, const int value,
                                 const int min, const int max, const Color color,
                                 const bool enabled, const int font_size) const -> int
{
    const default_style original_default = get_default_style();
    const component_style original_slider = get_component_style(SLIDER);

    default_style style_default = original_default;
    component_style style_slider = original_slider;
    style_default.text_size = font_size;
    apply_color(style_slider, color, false);
    style_slider.base_color_pressed = ColorToInt(color);
    set_default_style(style_default);
    set_component_style(SLIDER, style_slider);

    const int prev_state = GuiGetState();
    const bool interactive = enabled && max > min && !window_open();
    if (!interactive) {
        GuiSetState(STATE_DISABLED);
    }
    float slider_value = static_cast<float>(value);
    const std::string value_text = std::to_string(value);
    const std::string min_text = std::to_string(min);
    const std::string max_text = std::to_string(max);
    const float spacing = static_cast<float>(GuiGetStyle(DEFAULT, TEXT_SPACING));
    const float left_w = label.empty()
        ? 0.0f
        : MeasureTextEx(GuiGetFont(), label.c_str(), static_cast<float>(font_size), spacing).x +
            6.0f;
    // Measure right label width from fixed min/max bounds (NOT the live value) so track_bounds
    // stays identical across digit-count transitions — raygui identifies the dragged slider by
    // exact Rectangle equality (CHECK_BOUNDS_ID).
    const float right_w =
        std::max(
            MeasureTextEx(GuiGetFont(), min_text.c_str(), static_cast<float>(font_size), spacing).x,
            MeasureTextEx(GuiGetFont(), max_text.c_str(), static_cast<float>(font_size), spacing).x) +
        6.0f;
    const Rectangle track_bounds{bounds.x + left_w, bounds.y,
                                 std::max(32.0f, bounds.width - left_w - right_w), bounds.height};
    GuiSlider(track_bounds, label.c_str(), value_text.c_str(), &slider_value,
              static_cast<float>(min), static_cast<float>(std::max(min + 1, max)));
    if (!interactive) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(SLIDER, original_slider);

    return max <= min ? min : std::clamp(static_cast<int>(std::lround(slider_value)), min, max);
}

auto user_interface::draw_menu_slider(const int x, const int y, const int width, const int height,
                                      const std::string& label, const int value, const int min,
                                      const int max, const Color color, const bool enabled,
                                      const int font_size) const -> int
{
    const Rectangle bounds = active_grid->bounds(x, y, width, height);
    if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
        menu_slider_dragging = false;
    } else if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && pointer_in_active_bounds() &&
               CheckCollisionPointRec(GetMousePosition(), bounds)) {
        menu_slider_dragging = true;
    }
    const int result = draw_slider(bounds, label, value, min, max, color, enabled, font_size);
    return (pointer_in_active_bounds() || menu_slider_dragging) ? result : value;
}

auto user_interface::draw_progress(const Rectangle bounds, const std::string& label,
                                   const float fraction, const Color color,
                                   const bool indeterminate) const -> void
{
    const default_style original_default = get_default_style();
    const component_style original_progress = get_component_style(PROGRESSBAR);

    default_style style_default = original_default;
    component_style style_progress = original_progress;
    style_default.text_size = std::max(15, controls_font_size - 2);
    apply_color(style_progress, color, false);
    style_progress.base_color_pressed = ColorToInt(blend_color(WHITE, color, 0.45f));
    set_default_style(style_default);
    set_component_style(PROGRESSBAR, style_progress);

    const int prev_state = GuiGetState();
    if (window_open()) {
        GuiSetState(STATE_DISABLED);
    }

    float value = std::clamp(fraction, 0.0f, 1.0f);
    const std::string text = indeterminate ? std::format("{}...", label)
                                           : std::format("{}  {:.0f}%", label, value * 100.0f);
    if (indeterminate) {
        value = 0.35f;
    }
    GuiProgressBar(bounds, "", text.c_str(), &value, 0.0f, 1.0f);

    if (window_open()) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(PROGRESSBAR, original_progress);
}

auto user_interface::progress(const int x, const int y, const int width, const int height,
                              const std::string& label, const float fraction, const Color color,
                              const bool indeterminate) -> void
{
    draw_progress(active_grid->bounds(x, y, width, height), label, fraction, color, indeterminate);
}

auto user_interface::draw_enum_spinner(const Rectangle bounds, const std::string& label,
                                       const std::vector<std::string>& values, int* index,
                                       const Color color, const bool enabled,
                                       const int font_size) const -> int
{
    constexpr float arrow_width = 24.0f;
    const Rectangle left{bounds.x, bounds.y, arrow_width, bounds.height};
    const Rectangle right{bounds.x + bounds.width - arrow_width, bounds.y, arrow_width,
                          bounds.height};
    const Rectangle center{bounds.x + arrow_width, bounds.y,
                           std::max(1.0f, bounds.width - 2.0f * arrow_width), bounds.height};

    int current = values.empty() ? 0 : std::clamp(*index, 0, static_cast<int>(values.size()) - 1);
    const bool can_go_left = enabled && current > 0;
    const bool can_go_right =
        enabled && !values.empty() && current + 1 < static_cast<int>(values.size());

    const bool pointer_ok = pointer_in_active_bounds();
    if (draw_button(left, "<", color, can_go_left, font_size) && pointer_ok) {
        --current;
    }
    if (draw_button(right, ">", color, can_go_right, font_size) && pointer_ok) {
        ++current;
    }

    const std::string text =
        values.empty() ? label : std::format("{}{}", label, values[static_cast<size_t>(current)]);
    DrawRectangleRec(center, enabled ? WHITE : UI_BG_DISABLED);
    DrawRectangleLinesEx(center, 1.0f, enabled ? UI_BORDER_NEUTRAL : UI_BORDER_DISABLED);

    const int alignment = GuiGetStyle(LABEL, TEXT_ALIGNMENT);
    GuiSetStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER);
    draw_label(center, text, enabled ? UI_TEXT_PRIMARY : UI_TEXT_DISABLED, enabled, font_size);
    GuiSetStyle(LABEL, TEXT_ALIGNMENT, alignment);

    *index = current;
    return current;
}

auto user_interface::draw_status_box(const Rectangle bounds, const std::string& text,
                                     const Color text_color, const int font_size) const -> void
{
    DrawRectangleRec(bounds, UI_BG_WELL);
    DrawRectangleLinesEx(bounds, 1.0f, UI_BORDER);
    BeginScissorMode(static_cast<int>(bounds.x) + 6, static_cast<int>(bounds.y),
                     std::max(1, static_cast<int>(bounds.width) - 12),
                     std::max(1, static_cast<int>(bounds.height)));
    draw_label(Rectangle{bounds.x + 8.0f, bounds.y, std::max(1.0f, bounds.width - 16.0f),
                         bounds.height},
               text, text_color, true, font_size);
    EndScissorMode();
}

auto user_interface::draw_label(const Rectangle bounds, const std::string& text, const Color color,
                                const bool enabled, const int font_size) const -> int
{
    const default_style original_default = get_default_style();
    const component_style original_label = get_component_style(LABEL);

    default_style style_default = original_default;
    component_style style_label = original_label;
    style_default.text_size = font_size;
    apply_text_color(style_label, color);
    set_default_style(style_default);
    set_component_style(LABEL, style_label);

    const int prev_state = GuiGetState();
    if (!enabled || window_open()) {
        GuiSetState(STATE_DISABLED);
    }
    const int pressed = GuiLabel(bounds, text.c_str());
    if (!enabled || window_open()) {
        GuiSetState(prev_state);
    }

    set_default_style(original_default);
    set_component_style(LABEL, original_label);

    return pressed;
}

auto user_interface::button(const int x, const int y, const int width, const int height,
                            const std::string& text, const Color color, const bool enabled) -> bool
{
    const bool pressed =
        draw_menu_button(x, y, width, height, text, color, enabled, controls_font_size) != 0;
    return pressed && pointer_in_active_bounds();
}

auto user_interface::toggle(const int x, const int y, const int width, const int height,
                            const std::string& off_label, const std::string& on_label,
                            const bool value, const Color color, const bool enabled) -> bool
{
    int active = value ? 1 : 0;
    draw_menu_toggle_slider(x, y, width, height, off_label, on_label, &active, color, enabled,
                            controls_font_size);
    return pointer_in_active_bounds() ? active != 0 : value;
}

auto user_interface::checkbox(const int x, const int y, const int width, const int height,
                              const std::string& label_text, const bool value, const Color color,
                              const bool enabled) -> bool
{
    bool active = value;
    const Rectangle bounds = active_grid->bounds(x, y, width, height);
    const int prev_state = GuiGetState();
    if (!enabled || window_open()) {
        GuiSetState(STATE_DISABLED);
    }
    constexpr float box_size = 18.0f;
    GuiCheckBox(Rectangle{bounds.x + 2.0f, bounds.y + (bounds.height - box_size) / 2.0f, box_size,
                          box_size},
                "", &active);
    GuiSetState(prev_state);
    draw_label(Rectangle{bounds.x + box_size + 8.0f, bounds.y, bounds.width - (box_size + 8.0f),
                         bounds.height},
               label_text, enabled ? color : UI_TEXT_DISABLED, enabled, controls_font_size);
    return pointer_in_active_bounds() ? active : value;
}

auto user_interface::spinner(const int x, const int y, const int width, const int height,
                             const std::string& label_text, const int value, const int min,
                             const int max, const Color color, const bool enabled) -> int
{
    int current = value;
    draw_menu_spinner(x, y, width, height, label_text, &current, min, max, color, enabled,
                      controls_font_size);
    return pointer_in_active_bounds() ? current : value;
}

auto user_interface::slider(const int x, const int y, const int width, const int height,
                            const std::string& label_text, const int value, const int min,
                            const int max, const Color color, const bool enabled) -> int
{
    return draw_menu_slider(x, y, width, height, label_text, value, min, max, color, enabled,
                            controls_font_size);
}

auto user_interface::label(const int x, const int y, const int width, const int height,
                           const std::string& text, const Color color, const bool enabled) -> void
{
    draw_label(active_grid->bounds(x, y, width, height), text, color, enabled, controls_font_size);
}

auto user_interface::window_open() const -> bool
{
    return save_window || puzzle_space_file_window || help_window || ok_message || yes_no_message;
}

auto user_interface::pointer_in_active_bounds() const -> bool
{
    return !active_input_bounds || CheckCollisionPointRec(GetMousePosition(), *active_input_bounds);
}

auto user_interface::draw_graph_info(const int row) const -> int
{
    // Read-only stats inside a recessed box (not clickable fake buttons).
    const Rectangle box = active_grid->bounds(0, row, 2, 2);
    DrawRectangleRec(box, UI_BG_WELL);
    DrawRectangleLinesEx(box, 1.0f, UI_BORDER);

    const float half_h = box.height * 0.5f;
    const std::string line1 = std::format(
        "{} states ({} win) | {} links", format_count(state.get_state_count()),
        format_count(state.get_target_count()), format_count(state.get_link_count()));
    const std::string line2 = state.is_graph_complete()
        ? std::format("Nearest goal: {} moves",
                      state.get_path_length() > 0 ? state.get_path_length() - 1 : 0)
        : std::string("Local graph view (press G to populate)");

    draw_label(Rectangle{box.x + 8.0f, box.y + 1.0f, box.width - 16.0f, half_h}, line1,
               UI_TEXT_PRIMARY, true, std::max(15, controls_font_size - 2));
    draw_label(Rectangle{box.x + 8.0f, box.y + half_h - 1.0f, box.width - 16.0f, half_h}, line2,
               UI_TEXT_MUTED, true, std::max(15, controls_font_size - 2));

    return row + 2;
}

auto user_interface::draw_graph_controls(const int row) const -> int
{
    const bool state_space_running =
        state.search_is_running() && state.get_search_kind() == search_kind::state_space;
    const bool other_search_running =
        state.search_is_running() && state.get_search_kind() != search_kind::state_space;
    if (draw_menu_button(0, row, 1, 1,
                         other_search_running      ? "Busy"
                             : state_space_running ? "Cancel (G)"
                                                   : "Populate (G)",
                         state_space_running ? UI_ACCENT_DANGER : UI_ACCENT_PRIMARY,
                         !other_search_running, controls_font_size,
                         state_space_running || !other_search_running)) {
        input.populate_graph();
    }

    if (draw_menu_button(1, row, 1, 1, "Clear (C)", UI_NEUTRAL, true, controls_font_size)) {
        input.clear_graph();
    }

    int mark_solutions = input.mark_solutions;
    draw_menu_toggle_slider(0, row + 1, 1, 1, "Path Off (I)", "Path On (I)", &mark_solutions,
                            UI_ACCENT_PRIMARY, true, controls_font_size);
    if (mark_solutions != input.mark_solutions) {
        input.toggle_mark_solutions();
    }
    input.mark_path = input.mark_solutions;

    simulation_settings layout_cfg = get_settings();
    int planar = layout_cfg.planar_graph ? 1 : 0;
    draw_menu_toggle_slider(1, row + 1, 1, 1, "3D Graph", "2D Graph", &planar, UI_ACCENT_PRIMARY,
                            true, controls_font_size);
    if ((planar != 0) != layout_cfg.planar_graph) {
        layout_cfg.planar_graph = planar != 0;
        set_settings(layout_cfg);
        camera.set_planar(layout_cfg.planar_graph);
    }

    int next_row = row + 2;
    const search_snapshot snapshot = state.get_search_snapshot();
    if (state_space_running) {
        draw_progress(active_grid->bounds(0, next_row, 2, 1),
                      std::format("{} states | {}", format_count(snapshot.states_explored),
                                  format_duration(snapshot.elapsed_seconds)),
                      0.0f, UI_ACCENT_PRIMARY, true);
        ++next_row;
    } else if (snapshot.kind == search_kind::state_space &&
               snapshot.status == search_status::failed && !snapshot.error.empty()) {
        draw_label(active_grid->bounds(0, next_row, 2, 1), snapshot.error, UI_ACCENT_DANGER, true,
                   controls_font_size);
        ++next_row;
    }
    return next_row;
}

auto user_interface::draw_camera_controls(const int row) const -> int
{
    int lock_camera = input.camera_lock;
    draw_menu_toggle_slider(0, row, 1, 1, "Free (L)", "Locked (L)", &lock_camera,
                            UI_ACCENT_POSITIVE, true, controls_font_size);
    if (lock_camera != input.camera_lock) {
        input.toggle_camera_lock();
    }

    int lock_camera_mass_center = input.camera_mass_center_lock;
    draw_menu_toggle_slider(1, row, 1, 1, "Node (U)", "Graph (U)", &lock_camera_mass_center,
                            UI_ACCENT_POSITIVE, input.camera_lock, controls_font_size);
    if (lock_camera_mass_center != input.camera_mass_center_lock) {
        input.toggle_camera_mass_center_lock();
    }

    int projection = camera.projection == CAMERA_ORTHOGRAPHIC;
    draw_menu_toggle_slider(0, row + 1, 2, 1, "Perspective (Alt)", "Orthographic (Alt)",
                            &projection, UI_ACCENT_POSITIVE, !camera.planar, controls_font_size);
    if (projection != (camera.projection == CAMERA_ORTHOGRAPHIC)) {
        input.toggle_camera_projection();
    }

    return row + 2;
}

auto user_interface::get_background_color() -> Color
{
    return UI_BG_PANEL;
}

auto user_interface::help_popup() -> void
{
    if (!help_window) {
        return;
    }

    const int screen_width = GetScreenWidth();
    const int screen_height = GetScreenHeight();
    const float margin =
        std::min(24.0f, static_cast<float>(std::min(screen_width, screen_height)) * 0.04f);
    const float panel_width = std::min(960.0f, static_cast<float>(screen_width) - 2.0f * margin);
    const float panel_height = std::min(680.0f, static_cast<float>(screen_height) - 2.0f * margin);
    const Rectangle panel{(static_cast<float>(screen_width) - panel_width) / 2.0f,
                          (static_cast<float>(screen_height) - panel_height) / 2.0f, panel_width,
                          panel_height};

    DrawRectangle(0, 0, screen_width, screen_height, Fade(BLACK, 0.35f));
    draw_overlay_panel(panel);

    constexpr int padding = 14;
    const int inner_left = static_cast<int>(panel.x) + padding;
    const int inner_right = static_cast<int>(panel.x + panel.width) - padding;
    const int content_width = inner_right - inner_left;

    const int title_size = 24;
    const int tab_size = 18;
    const int body_size = 18;
    const int heading_size = 20;

    draw_overlay_text("Help", inner_left, static_cast<int>(panel.y) + 12, UI_TEXT_PRIMARY,
                      title_size);

    const Rectangle close_bounds{static_cast<float>(inner_right - 108),
                                 static_cast<float>(panel.y) + 10.0f, 108.0f, 32.0f};
    if (draw_button(close_bounds, "Close (?)", UI_NEUTRAL, true, tab_size, false, true)) {
        help_window = false;
        return;
    }

    const std::array<std::pair<help_section, const char*>, 3> tabs = {{
        {help_section::hotkeys, "Hotkeys"},
        {help_section::state_space, "State Space"},
        {help_section::puzzle_space, "Puzzle Space"},
    }};

    const auto tab_color = [](const help_section section)
    {
        switch (section) {
        case help_section::hotkeys:
            return UI_ACCENT_PRIMARY;
        case help_section::state_space:
            return UI_ACCENT_WARN;
        case help_section::puzzle_space:
            return UI_ACCENT_SEARCH;
        }
        return UI_NEUTRAL;
    };

    constexpr int tab_gap = 6;
    constexpr int tab_height = 34;
    const int tab_top = static_cast<int>(panel.y) + 50;
    const int tab_width = (content_width - 2 * tab_gap) / 3;
    for (size_t i = 0; i < tabs.size(); ++i) {
        const auto& [section, label] = tabs[i];
        const Rectangle bounds{
            static_cast<float>(inner_left + static_cast<int>(i) * (tab_width + tab_gap)),
            static_cast<float>(tab_top), static_cast<float>(tab_width),
            static_cast<float>(tab_height)};
        const bool selected = help_tab == section;
        if (draw_button(bounds, label, selected ? tab_color(section) : UI_NEUTRAL, true, tab_size,
                        selected, true) &&
            !selected) {
            help_tab = section;
            help_scroll = 0.0f;
        }
    }

    const int content_top = tab_top + tab_height + 10;
    const int content_bottom = static_cast<int>(panel.y + panel.height) - 30;
    const int content_height = std::max(1, content_bottom - content_top);

    struct help_entry
    {
        std::string heading;
        std::vector<std::string> lines;
    };
    std::vector<help_entry> entries;

    if (help_tab == help_section::hotkeys) {
        entries = {
            {"General",
             {"- ?  Toggle this help overlay", "- ,  Open or close Settings",
              "- Ctrl+S  Save the current board as a preset", "- N / M  Previous / next preset",
              "- R  Return to the start of the move history",
              "- P  Print the current state to the log", "- Tab  Toggle sliding-block edit mode"}},
            {"Graph and camera",
             {"- G  Populate the state-space graph; press again to cancel",
              "- C  Clear the graph and start over at the current state",
              "- Space  Step to the optimal next state",
              "- Backspace  Go back one move in the history",
              "- B / V  Jump to the nearest / farthest goal state",
              "- I  Mark goal states and the solution path",
              "- O  Draw lines from the current state to all goal states",
              "- Z  Color nodes by their distance to a goal",
              "- Left drag  Pan    Right drag  Rotate    Wheel  Zoom",
              "- Ctrl+Wheel  Field of view    Alt  Perspective / ortho",
              "- L  Lock the camera    U  Lock it to the graph center",
              "- Q + middle click  Select the state under the cursor"}},
            {"Board",
             {"- Click or drag pieces / cells to play; right-click clears in Sudoku",
              "- WASD or arrows  Move (sliding-block and 8-puzzle)",
              "- F2  Randomize    F3  Reset (puzzle-dependent)", "- 1-4  Select a digit (Sudoku)"}},
            {"Sliding-block edit mode (Tab)",
             {"- T  Toggle target    Y  Toggle wall    F  Free / restricted",
              "- X  Clear goal    Arrows  Add / remove a row or column",
              "- Left-click an empty cell, then the opposite corner to add a block",
              "- Right-click  Remove a block    Middle-click  Place the goal"}},
        };
    } else if (help_tab == help_section::state_space) {
        entries = {
            {"What this mode does",
             {"- Explores one concrete puzzle board. Populate (G) walks every legal move "
              "reachable from the current state and builds the complete reachable graph.",
              "- The search runs in the background and can be cancelled with G. Moves you make "
              "on the board also add states and edges to the graph as you go."}},
            {"What the graph shows",
             {"- Node = one board state. Edge = one legal transition between two states.",
              "- The layout is a live mass-spring simulation: connected states attract, all "
              "nodes repel. Drag and zoom the camera to inspect it.",
              "- 2D Graph flattens the layout; 3D is the default."}},
            {"Colors and overlays",
             {"- Blue: unvisited. Orange: start and visited. Green: goal states and solution "
              "path. Red: node under the cursor while Q is held.",
              "- I marks goals and the solution path. O connects the current state to every "
              "goal. Z colors nodes by distance to a goal."}},
            {"Navigating",
             {"- Q + middle click selects a node. Space follows an optimal move, Backspace "
              "undoes, B / V jump to nearest / farthest goal, R returns to start."}},
        };
    } else {
        entries = {
            {"What this mode does",
             {"- Searches a family of puzzles instead of one board. Board size, goal, movement "
              "rule, target and walls come from the current board.",
              "- Tries every block inventory between Min and Max Blocks (counting the target, "
              "excluding walls). Min Moves discards clusters with shorter optimal solutions."}},
            {"Partitions and clusters",
             {"- A partition is one exact multiset of block shapes. Moves never change the "
              "multiset, so partitions are explored independently in parallel.",
              "- A cluster is one connected, solvable component. Selecting a result loads its "
              "hardest state."}},
            {"Results",
             {"- Moves First ranks by required moves; Blocks First ranks by blocks, then fewest "
              "states, then moves.",
              "- Save Space / Load Space persist results. To explore a loaded result, switch to "
              "State Space and press G."}},
        };
    }

    const Color accent = tab_color(help_tab);
    const int text_width = content_width - 12;
    BeginScissorMode(inner_left, content_top, content_width, content_height);
    int y = content_top - static_cast<int>(help_scroll);
    for (const help_entry& entry : entries) {
        draw_overlay_text(entry.heading, inner_left, y, accent, heading_size);
        y += heading_size + 5;
        for (const std::string& line : entry.lines) {
            y = draw_wrapped_text(line, inner_left, y, text_width, UI_TEXT_PRIMARY, body_size, 14);
        }
        y += 8;
    }
    EndScissorMode();

    const int content_used = y + static_cast<int>(help_scroll) - content_top;
    const int max_scroll = std::max(0, content_used - content_height);
    if (CheckCollisionPointRec(
            GetMousePosition(),
            Rectangle{static_cast<float>(inner_left), static_cast<float>(content_top),
                      static_cast<float>(content_width), static_cast<float>(content_height)})) {
        help_scroll -= GetMouseWheelMove() * 44.0f;
    }
    help_scroll = Clamp(help_scroll, 0.0f, static_cast<float>(max_scroll));
    draw_scrollbar(inner_right, content_top, content_height, content_used, help_scroll);

    draw_overlay_text("Wheel scrolls  |  ? closes", inner_left,
                      static_cast<int>(panel.y + panel.height) - 26, UI_TEXT_MUTED, 16);
}

auto user_interface::draw_save_preset_popup() -> void
{
    if (!save_window) {
        return;
    }

    const int button = GuiTextInputBox(popup_bounds(), "Save as Preset", "Enter Preset Name",
                                       "Ok;Cancel", preset_comment.data(), 255, nullptr);
    if (button == 1) {
        state.save_current_to_preset_file(preset_comment.data());
    }
    if (button == 0 || button == 1 || button == 2) {
        save_window = false;
        TextCopy(preset_comment.data(), "\0");
    }
}

auto user_interface::draw_puzzle_space_file_popup() -> void
{
    if (!puzzle_space_file_window) {
        return;
    }

    const std::string title = puzzle_space_file_save ? "Save Puzzle Space" : "Load Puzzle Space";
    const std::string action = puzzle_space_file_save ? "Saved" : "Loaded";
    const int button = GuiTextInputBox(popup_bounds(), title.c_str(), "Enter filename", "Ok;Cancel",
                                       puzzle_space_filename.data(), 255, nullptr);
    if (button == 1) {
        const std::string path = puzzle_space_filename.data();
        const std::optional<std::string> error = puzzle_space_file_save
            ? state.save_puzzle_space_file(path)
            : state.load_puzzle_space_file(path);
        if (error) {
            message_title =
                puzzle_space_file_save ? "Can't Save Puzzle Space" : "Can't Load Puzzle Space";
            message_message = *error;
        } else {
            const puzzle_space_result* results = state.get_puzzle_space_results();
            const size_t count = results != nullptr ? results->clusters.size() : 0;
            message_title = puzzle_space_file_save ? "Puzzle Space Saved" : "Puzzle Space Loaded";
            message_message =
                std::format("{} {} clusters from \"{}\".", action, format_count(count), path);
        }
        ok_message = true;
    }
    if (button == 0 || button == 1 || button == 2) {
        puzzle_space_file_window = false;
    }
}

auto user_interface::draw_ok_message_box() -> void
{
    if (!ok_message) {
        return;
    }

    const int button =
        GuiMessageBox(popup_bounds(), message_title.c_str(), message_message.c_str(), "Ok");
    if (button == 0 || button == 1) {
        message_title = "";
        message_message = "";
        ok_message = false;
    }
}

auto user_interface::draw_yes_no_message_box() -> void
{
    if (!yes_no_message) {
        return;
    }

    const std::string buttons = std::format("{};{}", yes_no_yes_label, yes_no_no_label);
    const int button = GuiMessageBox(popup_bounds(), message_title.c_str(), message_message.c_str(),
                                     buttons.c_str());
    if (button == 1 && yes_no_handler) {
        yes_no_handler();
    } else if ((button == 0 || button == 2) && yes_no_handler_no) {
        yes_no_handler_no();
    }
    if (button == 0 || button == 1 || button == 2) {
        message_title = "";
        message_message = "";
        yes_no_handler = nullptr;
        yes_no_handler_no = nullptr;
        yes_no_yes_label = "Yes";
        yes_no_no_label = "No";
        yes_no_message = false;
    }
}

auto user_interface::draw_main_menu() -> void
{
    // Single toolbar: [Puzzle] [Preset] [State string representation] ... [Save] [Settings] [?]
    active_input_bounds.reset();
    active_grid = nullptr;

    const float screen_w = static_cast<float>(GetScreenWidth());
    constexpr float pad = static_cast<float>(MENU_PAD);
    constexpr float y = pad;
    constexpr float h = static_cast<float>(COMPACT_MENU_HEIGHT - 2 * MENU_PAD);
    const int bar_font = 18;

    const bool editing = state.presenter().editing();
    const bool custom_state = state.has_custom_state();

    // Left group: Puzzle type + Preset selector.
    const float puzzle_w = std::clamp(screen_w * 0.17f, 184.0f, 240.0f);
    const float preset_w = std::clamp(screen_w * 0.11f, 136.0f, 172.0f);
    // Right group: Save, Settings, Help.
    constexpr float help_w = 36.0f;
    constexpr float settings_w = 122.0f;
    constexpr float save_w = 68.0f;
    const float right_group_w = save_w + settings_w + help_w + 2.0f * pad;

    float x = pad;
    const std::vector<std::string> types = state.available_puzzle_types();
    int puzzle_index = 0;
    for (size_t i = 0; i < types.size(); ++i) {
        if (types[i] == state.current_puzzle_type()) {
            puzzle_index = static_cast<int>(i);
            break;
        }
    }
    int next_puzzle = puzzle_index;
    draw_enum_spinner(Rectangle{x, y, puzzle_w, h}, "", types, &next_puzzle, UI_NEUTRAL,
                      types.size() > 1 && !editing, bar_font);
    if (next_puzzle != puzzle_index && next_puzzle >= 0 &&
        next_puzzle < static_cast<int>(types.size())) {
        state.switch_puzzle(types[static_cast<size_t>(next_puzzle)]);
    }
    x += puzzle_w + pad;

    const size_t type_presets = state.get_type_preset_count();
    const size_t type_position = state.get_type_preset_position();
    int preset = custom_state ? -1 : static_cast<int>(type_position);
    draw_spinner(Rectangle{x, y, preset_w, h}, "Preset ", &preset, -1,
                 type_presets > 0 ? static_cast<int>(type_presets) : -1, UI_NEUTRAL,
                 !custom_state && type_presets > 0 && !state.presenter().editing(), bar_font);
    if (!custom_state && type_presets > 0) {
        if (preset >= static_cast<int>(type_presets) || preset > static_cast<int>(type_position)) {
            input.load_next_preset();
        } else if (preset < static_cast<int>(type_position)) {
            input.load_previous_preset();
        }
    }
    x += preset_w + pad;

    // Center flex readout: wide string state representation (gets the full remaining top bar width).
    const float right_x = std::max(x + pad, screen_w - pad - right_group_w);
    const float status_w = right_x - x - pad;
    if (status_w > 60.0f) {
        draw_status_box(Rectangle{x, y, status_w, h}, state.describe_current(), UI_TEXT_PRIMARY,
                        bar_font - 1);
    }

    // Right actions: Save, Settings, Help.
    float rx = right_x;
    if (draw_button(Rectangle{rx, y, save_w, h}, "Save", UI_NEUTRAL, true, bar_font)) {
        if (const std::optional<std::string>& reason = state.validate_current()) {
            message_title = "Can't Save Preset";
            message_message = std::format("Invalid Board: {}.", *reason);
            ok_message = true;
        } else {
            save_window = true;
        }
    }
    rx += save_w + pad;

    if (draw_button(Rectangle{rx, y, settings_w, h}, "Settings (,)",
                    input.settings_open ? UI_ACCENT_PRIMARY : UI_NEUTRAL, true, bar_font,
                    input.settings_open)) {
        input.toggle_settings();
    }
    rx += settings_w + pad;

    if (draw_button(Rectangle{rx, y, help_w, h}, "?", help_window ? UI_ACCENT_PRIMARY : UI_NEUTRAL,
                    true, bar_font, help_window)) {
        help_window = !help_window;
        if (help_window) {
            help_scroll = 0.0f;
        }
    }
}

auto user_interface::draw_controls_pane() -> void
{
    if (input.settings_open) {
        return;
    }

    const Rectangle bounds = controls_pane_bounds();
    const int panel_x = static_cast<int>(bounds.x);
    const int panel_y = static_cast<int>(bounds.y);
    const int panel_width = static_cast<int>(bounds.width);
    const int panel_height = static_cast<int>(bounds.height);

    controls_font_size = pane_font_size();

    DrawRectangleRec(bounds, UI_BG_PANEL);

    constexpr int footer_height = 30;
    const int content_left = panel_x + MENU_PAD;
    const int content_top = panel_y + MENU_PAD;
    const int content_bottom = panel_y + panel_height - footer_height;
    const int content_width = panel_width - 2 * MENU_PAD - 6; // reserve 6px for thin scrollbar
    const int content_height = std::max(1, content_bottom - content_top);

    constexpr int max_rows = 64;
    grid controls_grid(0, 0, 0, 0, 2, max_rows, MENU_PAD);
    controls_grid.update_bounds(content_left, content_top - static_cast<int>(controls_scroll),
                                content_width, max_rows * MENU_ROW_HEIGHT, 2, max_rows);
    active_grid = &controls_grid;

    int row = 0;
    const auto section = [&](const std::string& title, const Color section_color)
    {
        const Rectangle r = active_grid->bounds(0, row, 2, 1);
        const float text_w = MeasureTextEx(GuiGetFont(), title.c_str(),
                                           static_cast<float>(controls_font_size),
                                           static_cast<float>(GuiGetStyle(DEFAULT, TEXT_SPACING)))
                                 .x;
        draw_label(r, title, section_color, true, controls_font_size);
        const float line_x = r.x + text_w + 8.0f;
        const float line_y = r.y + r.height * 0.52f;
        if (line_x < r.x + r.width - 4.0f) {
            DrawLineEx(Vector2{line_x, line_y}, Vector2{r.x + r.width, line_y}, 1.0f, UI_BORDER);
        }
        ++row;
    };

    active_input_bounds =
        Rectangle{static_cast<float>(content_left), static_cast<float>(content_top),
                  static_cast<float>(content_width), static_cast<float>(content_height)};
    BeginScissorMode(content_left, content_top, content_width, content_height);

    section("Puzzle", UI_ACCENT_PRIMARY);
    row = state.presenter().draw_puzzle_controls(*this, row, UI_ACCENT_PRIMARY, state, input);

    if (state.presenter().supports_editing() && state.presenter().editing()) {
        section("Edit", UI_ACCENT_EDIT);
        row = state.presenter().draw_edit_controls(*this, row, UI_ACCENT_EDIT, state);
    }

    const bool can_search_space = state.presenter().supports_puzzle_space();
    const bool in_puzzle_space =
        state.get_search_mode() == search_mode::puzzle_space && can_search_space;
    if (state.get_search_mode() == search_mode::puzzle_space && !can_search_space) {
        state.set_search_mode(search_mode::state_space);
    }

    section(in_puzzle_space ? "Puzzle Space" : "Graph",
            in_puzzle_space ? UI_ACCENT_SEARCH : UI_ACCENT_PRIMARY);

    if (can_search_space) {
        const int previous_mode = in_puzzle_space ? 1 : 0;
        int puzzle_space_mode = previous_mode;
        draw_menu_toggle_slider(0, row, 2, 1, "State Space", "Puzzle Space", &puzzle_space_mode,
                                UI_ACCENT_SEARCH, true, controls_font_size);
        if (puzzle_space_mode != previous_mode) {
            state.set_search_mode(puzzle_space_mode != 0 ? search_mode::puzzle_space
                                                         : search_mode::state_space);
        }
        ++row;
    }

    if (in_puzzle_space) {
        row = state.presenter().draw_puzzle_space_controls(*this, row, UI_ACCENT_SEARCH, state,
                                                           input);
    } else {
        row = draw_graph_info(row);
        row = draw_graph_controls(row);
    }

    section("Camera", UI_ACCENT_POSITIVE);
    row = draw_camera_controls(row);

    EndScissorMode();
    active_input_bounds.reset();
    active_grid = nullptr;

    const int total_content_height = row * MENU_ROW_HEIGHT + MENU_PAD;
    const int max_scroll = std::max(0, total_content_height - content_height);
    if (CheckCollisionPointRec(
            GetMousePosition(),
            Rectangle{static_cast<float>(panel_x), static_cast<float>(content_top),
                      static_cast<float>(panel_width), static_cast<float>(content_height)})) {
        controls_scroll -= GetMouseWheelMove() * 44.0f;
    }
    controls_scroll = Clamp(controls_scroll, 0.0f, static_cast<float>(max_scroll));
    draw_scrollbar(panel_x + panel_width - 2, content_top, content_height, total_content_height,
                   controls_scroll);

    // Compact clipped preset name + status footer (short enough for the side column).
    const Rectangle footer{static_cast<float>(panel_x),
                           static_cast<float>(panel_y + panel_height - footer_height),
                           static_cast<float>(panel_width), static_cast<float>(footer_height)};
    DrawRectangleRec(footer, UI_BG_WELL);
    DrawLine(panel_x, static_cast<int>(footer.y), panel_x + panel_width, static_cast<int>(footer.y),
             UI_BORDER);

    const bool searching = state.search_is_running();
    const std::string& comment_text =
        searching ? state.get_search_origin_comment() : state.get_current_preset_comment();
    const std::string stripped =
        comment_text.size() >= 2 ? comment_text.substr(2) : comment_text;
    const std::string preset_name = (!searching && state.was_edited()) ? "Modified" : stripped;
    const std::string status = searching
        ? state.get_search_origin_status()
        : state.presenter().status_text(state.model(), state.get_current_state_id());
    const std::string footer_text =
        status.empty() ? preset_name : std::format("{}  |  {}", preset_name, status);

    BeginScissorMode(panel_x + 6, static_cast<int>(footer.y), std::max(1, panel_width - 12),
                     footer_height);
    draw_label(Rectangle{footer.x + 6.0f, footer.y, footer.width - 12.0f, footer.height},
               footer_text, UI_TEXT_PRIMARY, true, std::max(16, controls_font_size - 1));
    EndScissorMode();
}

auto user_interface::add_performance_sample(const double physics_ms, const double render_ms) -> void
{
    performance_samples[performance_head] = {GetTime(), static_cast<float>(physics_ms),
                                             static_cast<float>(render_ms)};
    performance_head = (performance_head + 1) % performance_capacity;
    performance_count = std::min(performance_count + 1, performance_capacity);
}

auto user_interface::draw_performance_graph(const int graph_x, const int graph_y, const int graph_w,
                                            const int graph_h) const -> void
{
    draw_overlay_panel(Rectangle{static_cast<float>(graph_x), static_cast<float>(graph_y),
                                 static_cast<float>(graph_w), static_cast<float>(graph_h)});

    const int axis_left = 48;
    const int axis_right = 10;
    const int axis_top = 28;
    const int axis_bottom = 22;
    const int plot_x = graph_x + axis_left;
    const int plot_y = graph_y + axis_top;
    const int plot_w = graph_w - axis_left - axis_right;
    const int plot_h = graph_h - axis_top - axis_bottom;

    const double now = GetTime();
    const double window_start = now - 10.0;
    const Color physics_color = UI_ACCENT_DANGER;
    const Color render_color = UI_ACCENT_PRIMARY;

    float max_ms = 16.7f;
    size_t visible_count = 0;
    std::vector<float> visible_values;
    visible_values.reserve(performance_count * 2);
    for (size_t i = 0; i < performance_count; ++i) {
        const size_t index = (performance_head + performance_capacity - performance_count + i) %
            performance_capacity;
        const performance_sample& sample = performance_samples[index];
        if (sample.time < window_start) {
            continue;
        }
        ++visible_count;
        visible_values.push_back(sample.physics_ms);
        visible_values.push_back(sample.render_ms);
    }
    if (!visible_values.empty()) {
        const size_t percentile_index =
            std::min(visible_values.size() - 1, static_cast<size_t>(visible_values.size() * 0.95));
        std::nth_element(visible_values.begin(), visible_values.begin() + percentile_index,
                         visible_values.end());
        max_ms = std::max(max_ms, visible_values[percentile_index] * 1.1f);
    }
    max_ms = std::ceil(max_ms / 5.0f) * 5.0f;

    for (int i = 0; i <= 4; ++i) {
        const int y = plot_y + plot_h - (plot_h * i) / 4;
        DrawLine(plot_x, y, plot_x + plot_w, y, Fade(UI_TEXT_PRIMARY, 0.12f));
        draw_overlay_text(TextFormat("%.1f", max_ms * static_cast<float>(i) / 4.0f), graph_x + 4,
                          y - 7, UI_TEXT_MUTED, 15);
    }
    draw_overlay_text("ms", graph_x + 4, graph_y + 4, UI_TEXT_MUTED, 15);

    for (int i = 0; i <= 2; ++i) {
        const int x = plot_x + (plot_w * i) / 2;
        DrawLine(x, plot_y, x, plot_y + plot_h, Fade(UI_TEXT_PRIMARY, 0.08f));
        if (i == 2) {
            const float spacing = static_cast<float>(GuiGetStyle(DEFAULT, TEXT_SPACING));
            const int label_width =
                static_cast<int>(MeasureTextEx(GuiGetFont(), "now", 15.0f, spacing).x);
            draw_overlay_text("now", x - label_width, plot_y + plot_h + 3, UI_TEXT_MUTED, 15);
        } else {
            draw_overlay_text(TextFormat("-%ds", (2 - i) * 5), x + (i == 0 ? 2 : -10),
                              plot_y + plot_h + 3, UI_TEXT_MUTED, 15);
        }
    }

    int legend_x = plot_x;
    const int legend_step = std::max(116, plot_w / 2);
    const auto legend = [&](const char* name, const Color color, const float value)
    {
        DrawLineEx(Vector2(static_cast<float>(legend_x), static_cast<float>(graph_y + 13)),
                   Vector2(static_cast<float>(legend_x + 14), static_cast<float>(graph_y + 13)),
                   2.0f, color);
        draw_overlay_text(TextFormat("%s %.1fms", name, value), legend_x + 18, graph_y + 5, color,
                          15);
        legend_x += legend_step;
    };
    const performance_sample* latest = performance_count > 0
        ? &performance_samples[(performance_head + performance_capacity - 1) % performance_capacity]
        : nullptr;
    legend("Phys", physics_color, latest ? latest->physics_ms : 0.0f);
    legend("Rend", render_color, latest ? latest->render_ms : 0.0f);

    if (visible_count >= 2 && plot_w > 4 && plot_h > 4) {
        const size_t stride = std::max<size_t>(1, visible_count / static_cast<size_t>(plot_w));
        std::array<std::vector<Vector2>, 2> lines;
        for (auto& line : lines) {
            line.reserve(visible_count / stride + 2);
        }
        const std::array<Color, 2> line_colors = {physics_color, render_color};

        size_t visible_index = 0;
        for (size_t i = 0; i < performance_count; ++i) {
            const size_t index = (performance_head + performance_capacity - performance_count + i) %
                performance_capacity;
            const performance_sample& sample = performance_samples[index];
            if (sample.time < window_start) {
                continue;
            }

            const bool last = visible_index + 1 == visible_count;
            if (visible_index % stride == 0 || last) {
                const float x = static_cast<float>(plot_x) +
                    static_cast<float>((sample.time - window_start) / 10.0) * plot_w;
                const std::array<float, 2> values = {sample.physics_ms, sample.render_ms};
                for (size_t series = 0; series < values.size(); ++series) {
                    const float y = static_cast<float>(plot_y + plot_h) -
                        std::min(values[series], max_ms) / max_ms * plot_h;
                    lines[series].push_back(Vector2(x, y));
                }
            }
            ++visible_index;
        }

        for (size_t series = 0; series < lines.size(); ++series) {
            if (lines[series].size() >= 2) {
                DrawLineStrip(lines[series].data(), static_cast<int>(lines[series].size()),
                              line_colors[series]);
            }
        }
    }
}

auto user_interface::draw_settings_pane() -> void
{
    if (!input.settings_open) {
        return;
    }

    const Rectangle bounds = controls_pane_bounds();
    const int panel_x = static_cast<int>(bounds.x);
    const int panel_y = static_cast<int>(bounds.y);
    const int panel_width = static_cast<int>(bounds.width);
    const int panel_height = static_cast<int>(bounds.height);
    const int font_size = pane_font_size();

    DrawRectangleRec(bounds, UI_BG_PANEL);

    simulation_settings cfg = get_settings();

    // Section tabs: three columns, two compact rows.
    const std::array<std::pair<settings_section, const char*>, 6> sections = {{
        {settings_section::barnes_hut, "Barnes-Hut"},
        {settings_section::physics, "Physics"},
        {settings_section::links, "Links"},
        {settings_section::camera, "Camera"},
        {settings_section::rendering, "Rendering"},
        {settings_section::performance, "Perf"},
    }};

    constexpr int tab_gap = 4;
    constexpr int tab_height = 32;
    const int tab_left = panel_x + MENU_PAD;
    const int tab_top = panel_y + MENU_PAD;
    const int tab_width = (panel_width - 2 * MENU_PAD - 2 * tab_gap) / 3;
    for (size_t i = 0; i < sections.size(); ++i) {
        const auto& [section, label] = sections[i];
        const int column = static_cast<int>(i) % 3;
        const int line = static_cast<int>(i) / 3;
        const bool selected = settings_tab == section;
        if (draw_button(Rectangle{static_cast<float>(tab_left + column * (tab_width + tab_gap)),
                                  static_cast<float>(tab_top + line * (tab_height + tab_gap)),
                                  static_cast<float>(tab_width), static_cast<float>(tab_height)},
                        label, selected ? UI_ACCENT_PRIMARY : UI_NEUTRAL, true,
                        std::max(16, font_size - 1), selected)) {
            settings_tab = section;
            settings_scroll = 0.0f;
        }
    }

    constexpr int footer_gap = 5;
    constexpr int footer_height = 34;
    const int footer_y = panel_y + panel_height - footer_height - MENU_PAD;
    const int footer_width = (panel_width - 2 * MENU_PAD - footer_gap) / 2;
    if (draw_button(Rectangle{static_cast<float>(tab_left), static_cast<float>(footer_y),
                              static_cast<float>(footer_width), static_cast<float>(footer_height)},
                    "Reset All", UI_ACCENT_DANGER, true, font_size)) {
        cfg = default_settings();
        camera.fov = cfg.fov;
        camera.distance = cfg.camera_distance;
    }
    if (draw_button(Rectangle{static_cast<float>(tab_left + footer_width + footer_gap),
                              static_cast<float>(footer_y), static_cast<float>(footer_width),
                              static_cast<float>(footer_height)},
                    "Close (,)", UI_NEUTRAL, true, font_size)) {
        input.settings_open = false;
        save_settings();
    }

    // Scrollable parameter pane between the section tabs and the footer.
    const int pane_x = panel_x + MENU_PAD;
    const int pane_width = panel_width - 2 * MENU_PAD - 6;
    const int pane_top = tab_top + 2 * (tab_height + tab_gap) + 5;
    const int pane_bottom = footer_y - footer_gap;
    const int settings_pane_height = std::max(1, pane_bottom - pane_top);
    const int info_font_size = std::max(15, font_size - 2);
    const bool modal_blocked = window_open();

    DrawLine(panel_x + MENU_PAD, pane_top - 3, panel_x + panel_width - MENU_PAD, pane_top - 3,
             UI_BORDER);

    active_input_bounds =
        Rectangle{static_cast<float>(pane_x), static_cast<float>(pane_top),
                  static_cast<float>(pane_width), static_cast<float>(settings_pane_height)};
    BeginScissorMode(pane_x, pane_top, pane_width, settings_pane_height);
    float row_y = static_cast<float>(pane_top) - settings_scroll;

    const auto float_row = [&](const char* label, float& value, const float min, const float max)
    {
        draw_label(
            Rectangle{static_cast<float>(pane_x), row_y, static_cast<float>(pane_width), 22.0f},
            std::format("{}: {:.3f}", label, value), UI_TEXT_PRIMARY, true, font_size);
        const float previous = value;
        const int prev_state = GuiGetState();
        if (modal_blocked) {
            GuiSetState(STATE_DISABLED);
        }
        GuiSlider(Rectangle{static_cast<float>(pane_x), row_y + 23.0f,
                            static_cast<float>(pane_width), 18.0f},
                  "", "", &value, min, max);
        if (modal_blocked) {
            GuiSetState(prev_state);
        }
        if (!pointer_in_active_bounds() || modal_blocked) {
            value = previous;
        }
        row_y += 46.0f;
    };
    const auto int_row = [&](const char* label, int& value, const int min, const int max)
    {
        constexpr float spin_w = 118.0f;
        draw_label(Rectangle{static_cast<float>(pane_x), row_y,
                             static_cast<float>(pane_width) - spin_w - 6.0f, 30.0f},
                   label, UI_TEXT_PRIMARY, true, font_size);
        const int previous = value;
        draw_spinner(Rectangle{static_cast<float>(pane_x + pane_width) - spin_w, row_y, spin_w,
                               30.0f},
                     "", &value, min, max, UI_NEUTRAL, true, font_size);
        if (!pointer_in_active_bounds() || modal_blocked) {
            value = previous;
        }
        row_y += 36.0f;
    };
    const auto bool_row = [&](const char* label, bool& value, const bool enabled = true)
    {
        const int prev_state = GuiGetState();
        if (!enabled || modal_blocked) {
            GuiSetState(STATE_DISABLED);
        }
        const bool previous = value;
        GuiCheckBox(Rectangle{static_cast<float>(pane_x), row_y + 4.0f, 22.0f, 22.0f}, "", &value);
        GuiSetState(prev_state);
        if (!pointer_in_active_bounds() || !enabled || modal_blocked) {
            value = previous;
        }
        draw_label(Rectangle{static_cast<float>(pane_x + 30), row_y,
                             static_cast<float>(pane_width - 30), 30.0f},
                   label, enabled ? UI_TEXT_PRIMARY : UI_TEXT_DISABLED, enabled, font_size);
        row_y += 32.0f;
    };
    const auto info_row = [&](const std::string& text)
    {
        draw_label(
            Rectangle{static_cast<float>(pane_x), row_y, static_cast<float>(pane_width), 22.0f},
            text, UI_TEXT_MUTED, true, info_font_size);
        row_y += 24.0f;
    };

    switch (settings_tab) {
    case settings_section::barnes_hut:
        float_row("Theta", cfg.theta, 0.4f, 2.5f);
        float_row("Repulsion strength", cfg.bh_force, 0.0f, 10.0f);
        float_row("Softening", cfg.softening, 0.001f, 1.0f);
        int_row("Tree depth", cfg.max_depth, 6, octree::MAX_DEPTH_LIMIT);
        int_row("Rebuild interval", cfg.rebuild_interval, 1, 4);
        bool_row("Async octree build", cfg.async_octree);
        break;
    case settings_section::physics:
        float_row("Simulation speed", cfg.sim_speed, 0.25f, 8.0f);
        float_row("Target UPS", cfg.target_ups, 30.0f, 240.0f);
        float_row("Verlet damping", cfg.verlet_dampening, 0.0f, 0.5f);
        float_row("Mass", cfg.mass, 0.1f, 10.0f);
        float_row("Max step", cfg.max_step, 0.1f, 5.0f);
        break;
    case settings_section::links:
        float_row("Spring K", cfg.spring_k, 0.0f, 5.0f);
        float_row("Spring damping", cfg.dampening_k, 0.0f, 1.5f);
        float_row("Minimum length", cfg.rest_length, 0.5f, 15.0f);
        int_row("Projection iterations", cfg.constraint_iterations, 1, 4);
        float_row("Projection relaxation", cfg.constraint_relaxation, 0.1f, 1.0f);
        int_row("Projection interval", cfg.constraint_interval, 1, 4);
        float_row("Initial spread", cfg.spawn_spread, 0.0f, 1.0f);
        break;
    case settings_section::camera:
        {
            const float old_fov = cfg.fov;
            const float old_distance = cfg.camera_distance;
            float_row("Field of view", cfg.fov, 10.0f, 540.0f);
            float_row("Distance", cfg.camera_distance, 2.0f, 2000.0f);
            float_row("Smoothing speed", cfg.camera_smooth_speed, 1.0f, 60.0f);
            float_row("Zoom speed", cfg.zoom_speed, 0.1f, 10.0f);
            float_row("FOV speed", cfg.fov_speed, 0.1f, 10.0f);
            float_row("Pan speed", cfg.pan_speed, 0.1f, 10.0f);
            float_row("Rotate speed", cfg.rot_speed, 0.1f, 10.0f);
            if (std::fabs(cfg.fov - old_fov) > 1e-5f) {
                camera.fov = cfg.fov;
            }
            if (std::fabs(cfg.camera_distance - old_distance) > 1e-5f) {
                camera.distance = cfg.camera_distance;
            }
            break;
        }
    case settings_section::rendering:
        float_row("Node size", cfg.vertex_size, 0.0f, 3.0f);
        float_row("Solution node size", cfg.solution_node_size, 0.0f, 6.0f);
        float_row("Visited node size", cfg.visited_node_size, 0.0f, 6.0f);
        bool_row("Draw nodes", cfg.draw_nodes);
        bool_row("Draw edges", cfg.draw_edges);
        int_row("Edge stride", cfg.edge_stride, 1, 16);
        bool_row("Billboard nodes", cfg.billboard_nodes);
        bool_row("Show HUD labels", cfg.show_labels);
        bool_row("Show physics debug", cfg.show_debug);
        bool_row("Show perf graph", cfg.show_performance_overlay);
        bool_row("Show RAM overlay", cfg.show_memory_overlay);
        break;
    case settings_section::performance:
        {
            int_row("Log level (0/1/2)", cfg.log_level, 0, 2);
            bool_row("GPU physics (OpenGL 4.3)", cfg.gpu_physics, gpu::available());
            info_row(std::format("Backend: {}", gpu::active() ? "GPU" : "CPU"));
            if (!gpu::available()) {
                info_row(std::format("GPU unavailable: {}", gpu::runtime_status().error));
            }
            int_row("Worker threads (0=auto)", cfg.worker_threads, 0, 64);
            info_row(std::format("Active workers: {} (applies on restart)",
                                 active_worker_threads()));
            int_row("Search threads (0=auto)", cfg.search_threads, 0, 64);
            info_row(std::format("Active search: {} (next search)",
                                 state.search_is_running()
                                     ? state.search_thread_count()
                                     : resolve_search_threads(cfg.search_threads)));
            int_row("Small task block", cfg.small_task_block_size, 1, 4096);
            int_row("Large task block", cfg.large_task_block_size, 1, 4096);
            break;
        }
    }

    EndScissorMode();
    active_input_bounds.reset();

    const int content_height = static_cast<int>(row_y + settings_scroll) - pane_top;
    const int max_scroll = std::max(0, content_height - settings_pane_height);
    if (CheckCollisionPointRec(GetMousePosition(),
                               Rectangle(static_cast<float>(panel_x), static_cast<float>(pane_top),
                                         static_cast<float>(panel_width),
                                         static_cast<float>(settings_pane_height)))) {
        settings_scroll = Clamp(settings_scroll - GetMouseWheelMove() * 44.0f, 0.0f,
                                static_cast<float>(max_scroll));
    } else {
        settings_scroll = Clamp(settings_scroll, 0.0f, static_cast<float>(max_scroll));
    }
    draw_scrollbar(panel_x + panel_width - 2, pane_top, settings_pane_height, content_height,
                   settings_scroll);

    set_settings(cfg);
}

auto user_interface::draw_board() -> void
{
    puzzle_presenter& presenter = state.presenter();
    const state_id id = state.get_current_state_id();

    puzzle_canvas canvas;
    canvas.bounds = board_canvas_bounds();
    canvas.columns = presenter.board_columns(state.model(), id);
    canvas.rows = presenter.board_rows(state.model(), id);
    canvas.padding = BOARD_PADDING;

    presenter.draw_board(canvas, state);
}

auto user_interface::set_renderer_memory(const size_t cpu_bytes, const size_t gpu_bytes) -> void
{
    renderer_cpu_bytes = cpu_bytes;
    renderer_gpu_bytes = gpu_bytes;
}

auto user_interface::draw_overlay_panel(const Rectangle bounds) const -> void
{
    DrawRectangle(static_cast<int>(bounds.x) + 2, static_cast<int>(bounds.y) + 2,
                  static_cast<int>(bounds.width), static_cast<int>(bounds.height),
                  Fade(BLACK, 0.10f));
    DrawRectangleRec(bounds, Fade(UI_BG_PANEL, 0.92f));
    DrawRectangleLinesEx(bounds, 1.0f, UI_BORDER);
}

auto user_interface::draw_overlay_text(const std::string& text, const int x, const int y,
                                       const Color color, const int font_size) const -> void
{
    DrawTextEx(GuiGetFont(), text.c_str(), Vector2{static_cast<float>(x), static_cast<float>(y)},
               static_cast<float>(font_size),
               static_cast<float>(GuiGetStyle(DEFAULT, TEXT_SPACING)), color);
}

auto user_interface::draw_performance_overlay() -> void
{
    const Rectangle bounds = performance_overlay_bounds();
    draw_performance_graph(static_cast<int>(bounds.x), static_cast<int>(bounds.y),
                           static_cast<int>(bounds.width), static_cast<int>(bounds.height));
}

auto user_interface::draw_memory_overlay() -> void
{
    memory_usage usage = state.memory_usage();
    usage.renderer_cpu = renderer_cpu_bytes;
    usage.renderer_gpu = renderer_gpu_bytes;

    const memory_tracker::snapshot heap = memory_tracker::get_snapshot();
    const search_snapshot search = state.get_search_snapshot();

    std::vector<std::pair<std::string, Color>> lines;
    lines.reserve(14);
    lines.emplace_back(std::format("Tracked RAM: {}", format_memory(usage.total())),
                       UI_TEXT_PRIMARY);
    if (heap.peak_bytes > 0) {
        lines.emplace_back(std::format("Heap: {} (peak {})", format_memory(heap.live_bytes),
                                       format_memory(heap.peak_bytes)),
                           UI_TEXT_PRIMARY);
    }
    if (search.running() && search.kind == search_kind::puzzle_space) {
        lines.emplace_back(std::format("Search: {} (peak {})", format_memory(usage.search),
                                       format_memory(search.estimated_peak_bytes)),
                           UI_TEXT_PRIMARY);
    } else if (usage.search > 0) {
        lines.emplace_back(std::format("Search: {}", format_memory(usage.search)), UI_TEXT_PRIMARY);
    }
    lines.emplace_back(std::format("Model: {}  Graph: {}", format_memory(usage.model),
                                   format_memory(usage.graph)),
                       UI_TEXT_PRIMARY);
    if (usage.results > 0) {
        lines.emplace_back(std::format("Results: {}", format_memory(usage.results)),
                           UI_TEXT_PRIMARY);
    }
    lines.emplace_back(std::format("CPU phys: {}  Octree: {}", format_memory(usage.physics_cpu),
                                   format_memory(usage.physics_octree)),
                       UI_TEXT_PRIMARY);
    lines.emplace_back(std::format("GPU phys: {}  Octree: {}", format_memory(usage.gpu_physics),
                                   format_memory(usage.gpu_octree)),
                       UI_TEXT_PRIMARY);
    lines.emplace_back(std::format("Render CPU: {}  GPU: {}", format_memory(usage.renderer_cpu),
                                   format_memory(usage.renderer_gpu)),
                       UI_TEXT_PRIMARY);
    if (usage.physics_readback > 0) {
        lines.emplace_back(std::format("Readback: {}", format_memory(usage.physics_readback)),
                           UI_TEXT_MUTED);
    }

    const Rectangle max_bounds = memory_overlay_bounds();
    const float h =
        std::min(max_bounds.height, static_cast<float>(lines.size() * OVERLAY_LINE_HEIGHT + 14));
    const Rectangle bounds{max_bounds.x,
                           static_cast<float>(GetScreenHeight() - OVERLAY_MARGIN) - h,
                           max_bounds.width, h};
    draw_overlay_panel(bounds);

    const int left = static_cast<int>(bounds.x) + 8;
    int y = static_cast<int>(bounds.y) + 7;
    for (const auto& [text, color] : lines) {
        draw_overlay_text(text, left, y, color, OVERLAY_FONT_SIZE - 1);
        y += OVERLAY_LINE_HEIGHT;
    }
}

auto user_interface::draw_graph_overlay(const int fps, const int ups, const size_t mass_count,
                                        const size_t spring_count) -> void
{
    const simulation_settings cfg = get_settings();
    const int left_x = right_pane_x() + OVERLAY_MARGIN;

    if (cfg.show_labels) {
        constexpr int hud_w = 184;
        constexpr int hud_h = 4 * OVERLAY_LINE_HEIGHT + 12;
        const Rectangle panel{static_cast<float>(left_x),
                              static_cast<float>(COMPACT_MENU_HEIGHT + OVERLAY_MARGIN),
                              static_cast<float>(hud_w), static_cast<float>(hud_h)};
        draw_overlay_panel(panel);

        const int tx = left_x + 8;
        int ty = static_cast<int>(panel.y) + 6;
        draw_overlay_text(std::format("Dist {:7.1f}", camera.distance), tx, ty, UI_TEXT_PRIMARY);
        ty += OVERLAY_LINE_HEIGHT;
        draw_overlay_text(std::format("FoV  {:7.1f}", camera.fov), tx, ty, UI_TEXT_PRIMARY);
        ty += OVERLAY_LINE_HEIGHT;
        draw_overlay_text(std::format("FPS  {:7d}", fps), tx, ty, UI_ACCENT_POSITIVE);
        ty += OVERLAY_LINE_HEIGHT;
        draw_overlay_text(std::format("UPS  {:7d}", ups), tx, ty, UI_ACCENT_WARN);
    }

    if (cfg.show_debug) {
        constexpr int dbg_w = 216;
        constexpr int dbg_h = 2 * OVERLAY_LINE_HEIGHT + 12;
        const Rectangle panel{static_cast<float>(left_x),
                              static_cast<float>(GetScreenHeight() - OVERLAY_MARGIN - dbg_h),
                              static_cast<float>(dbg_w), static_cast<float>(dbg_h)};
        draw_overlay_panel(panel);

        const int tx = left_x + 8;
        int ty = static_cast<int>(panel.y) + 6;
        draw_overlay_text(std::format("Masses  {}", format_count(mass_count)), tx, ty,
                          UI_TEXT_PRIMARY);
        ty += OVERLAY_LINE_HEIGHT;
        draw_overlay_text(std::format("Springs {}", format_count(spring_count)), tx, ty,
                          UI_TEXT_PRIMARY);
    }
}

auto user_interface::draw(const int fps, const int ups, const size_t mass_count,
                          const size_t spring_count) -> void
{
    const auto visitor = overloads{[&](const show_ok_message& msg)
                                   {
                                       message_title = msg.title;
                                       message_message = msg.message;
                                       ok_message = true;
                                   },
                                   [&](const show_yes_no_message& msg)
                                   {
                                       message_title = msg.title;
                                       message_message = msg.message;
                                       yes_no_yes_label = "Yes";
                                       yes_no_no_label = "No";
                                       yes_no_handler = msg.on_yes;
                                       yes_no_handler_no = nullptr;
                                       yes_no_message = true;
                                   },
                                   [&](const show_save_preset_window&) { save_window = true; },
                                   [&](const show_puzzle_space_file_window& msg)
                                   {
                                       puzzle_space_file_window = true;
                                       puzzle_space_file_save = msg.save;
                                   },
                                   [&](const toggle_help_window&)
                                   {
                                       help_window = !help_window;
                                       if (help_window) {
                                           help_scroll = 0.0f;
                                       }
                                   }};

    while (!input.ui_commands.empty()) {
        const ui_command& cmd = input.ui_commands.front();

        cmd.visit(visitor);

        input.ui_commands.pop();
    }

    input.text_input_open = save_window || puzzle_space_file_window;
    input.disable = window_open();

    draw_graph_overlay(fps, ups, mass_count, spring_count);
    const simulation_settings overlay_settings = get_settings();
    if (overlay_settings.show_performance_overlay) {
        draw_performance_overlay();
    }
    if (overlay_settings.show_memory_overlay) {
        draw_memory_overlay();
    }
    draw_controls_pane();
    draw_settings_pane();
    help_popup();
    draw_save_preset_popup();
    draw_puzzle_space_file_popup();
    draw_ok_message_box();
    draw_yes_no_message_box();

    // Popups may have opened or closed during this draw. Reflect that before the next input pass.
    input.text_input_open = save_window || puzzle_space_file_window;
}

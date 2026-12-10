#ifndef LAYOUT_HPP_
#define LAYOUT_HPP_

#include "config.hpp"

#include <algorithm>
#include <raylib.h>

// Always-visible overlays in the panes. They must stay outside the interactive area checks in
// input_handler so clicks on them do not move blocks or manipulate the graph camera.
inline constexpr int OVERLAY_MARGIN = 8;
inline constexpr int OVERLAY_FONT_SIZE = 18;
inline constexpr int OVERLAY_LINE_HEIGHT = 22;

// The lower part of the window is split into a compact left sidebar (controls above the board)
// and a wide graph viewport. All pane geometry is derived from the current window size.
inline auto content_height() -> int
{
    return std::max(1, GetScreenHeight() - COMPACT_MENU_HEIGHT);
}

inline auto left_pane_width() -> int
{
    const int screen_w = std::max(1, GetScreenWidth());
    const int preferred = std::clamp(screen_w / 4, 340, 480);
    return std::min(preferred, std::max(1, screen_w / 2));
}

// Font size scaled cleanly for the compact sidebar controls.
inline auto pane_font_size() -> int
{
    return std::clamp(left_pane_width() / 20, 18, 20);
}

inline auto right_pane_x() -> int
{
    return left_pane_width();
}

inline auto right_pane_width() -> int
{
    return std::max(1, GetScreenWidth() - left_pane_width());
}

// Split the left column so the controls stay roomy while keeping the puzzle board generous.
inline auto controls_pane_height() -> int
{
    const int total = content_height();
    return std::max(1, total * 52 / 100);
}

inline auto controls_pane_bounds() -> Rectangle
{
    return Rectangle{0.0f, static_cast<float>(COMPACT_MENU_HEIGHT),
                     static_cast<float>(left_pane_width()),
                     static_cast<float>(controls_pane_height())};
}

inline auto board_pane_bounds() -> Rectangle
{
    const int top = COMPACT_MENU_HEIGHT + controls_pane_height();
    return Rectangle{0.0f, static_cast<float>(top), static_cast<float>(left_pane_width()),
                     static_cast<float>(std::max(1, GetScreenHeight() - top))};
}

// Board coordinates are local to the render texture, which starts at the top of the left column.
inline auto board_canvas_bounds() -> Rectangle
{
    return Rectangle{
        0.0f, static_cast<float>(controls_pane_height()), static_cast<float>(left_pane_width()),
        static_cast<float>(std::max(1, GetScreenHeight() - COMPACT_MENU_HEIGHT - controls_pane_height()))};
}

inline auto graph_pane_bounds() -> Rectangle
{
    return Rectangle{static_cast<float>(right_pane_x()), static_cast<float>(COMPACT_MENU_HEIGHT),
                     static_cast<float>(right_pane_width()), static_cast<float>(content_height())};
}

inline auto performance_overlay_bounds() -> Rectangle
{
    const int pane_width = right_pane_width();
    const int pane_height = content_height();
    const int width = std::max(1, std::min(350, pane_width - 2 * OVERLAY_MARGIN));
    const int height = std::max(1, std::min(152, pane_height - 2 * OVERLAY_MARGIN));
    return Rectangle{static_cast<float>(GetScreenWidth() - OVERLAY_MARGIN - width),
                     static_cast<float>(COMPACT_MENU_HEIGHT + OVERLAY_MARGIN),
                     static_cast<float>(width), static_cast<float>(height)};
}

inline auto memory_overlay_bounds() -> Rectangle
{
    const int pane_width = right_pane_width();
    const int pane_height = content_height();
    const int width = std::max(1, std::min(340, pane_width - 2 * OVERLAY_MARGIN));
    const int height = std::max(1, std::min(320, pane_height - 2 * OVERLAY_MARGIN));
    return Rectangle{static_cast<float>(GetScreenWidth() - OVERLAY_MARGIN - width),
                     static_cast<float>(GetScreenHeight() - OVERLAY_MARGIN - height),
                     static_cast<float>(width), static_cast<float>(height)};
}

#endif

#pragma once

#include <cmath>
#include <compare>
#include <cstdint>

namespace peek::core {

struct DipTag {};
struct PxTag {};

template <typename T, typename UnitTag>
struct Point2D {
    T x{};
    T y{};

    constexpr auto operator<=>(const Point2D&) const = default;
};

template <typename T, typename UnitTag>
struct Size2D {
    T width{};
    T height{};

    constexpr auto operator<=>(const Size2D&) const = default;
    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return width <= T{0} || height <= T{0};
    }
};

template <typename T, typename UnitTag>
struct Rect2D {
    T x{};
    T y{};
    T width{};
    T height{};

    constexpr auto operator<=>(const Rect2D&) const = default;

    [[nodiscard]] constexpr T Left() const noexcept { return x; }
    [[nodiscard]] constexpr T Top() const noexcept { return y; }
    [[nodiscard]] constexpr T Right() const noexcept { return x + width; }
    [[nodiscard]] constexpr T Bottom() const noexcept { return y + height; }

    [[nodiscard]] constexpr bool Contains(Point2D<T, UnitTag> pt) const noexcept {
        return pt.x >= x && pt.x <= (x + width) && pt.y >= y && pt.y <= (y + height);
    }

    [[nodiscard]] constexpr Point2D<T, UnitTag> Center() const noexcept {
        return {x + width / T{2}, y + height / T{2}};
    }
};

using DipPoint = Point2D<float, DipTag>;
using DipSize = Size2D<float, DipTag>;
using DipRect = Rect2D<float, DipTag>;

using PxPoint = Point2D<std::int32_t, PxTag>;
using PxSize = Size2D<std::int32_t, PxTag>;
using PxRect = Rect2D<std::int32_t, PxTag>;

[[nodiscard]] constexpr DipPoint ToDip(PxPoint p, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {static_cast<float>(p.x) / safe_scale, static_cast<float>(p.y) / safe_scale};
}

[[nodiscard]] constexpr DipSize ToDip(PxSize s, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {static_cast<float>(s.width) / safe_scale, static_cast<float>(s.height) / safe_scale};
}

[[nodiscard]] constexpr DipRect ToDip(PxRect r, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {
        static_cast<float>(r.x) / safe_scale,
        static_cast<float>(r.y) / safe_scale,
        static_cast<float>(r.width) / safe_scale,
        static_cast<float>(r.height) / safe_scale,
    };
}

[[nodiscard]] inline PxPoint ToPx(DipPoint p, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {
        static_cast<std::int32_t>(std::lround(p.x * safe_scale)),
        static_cast<std::int32_t>(std::lround(p.y * safe_scale)),
    };
}

[[nodiscard]] inline PxSize ToPx(DipSize s, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {
        static_cast<std::int32_t>(std::lround(s.width * safe_scale)),
        static_cast<std::int32_t>(std::lround(s.height * safe_scale)),
    };
}

[[nodiscard]] inline PxRect ToPx(DipRect r, float dpi_scale) noexcept {
    const float safe_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    return {
        static_cast<std::int32_t>(std::lround(r.x * safe_scale)),
        static_cast<std::int32_t>(std::lround(r.y * safe_scale)),
        static_cast<std::int32_t>(std::lround(r.width * safe_scale)),
        static_cast<std::int32_t>(std::lround(r.height * safe_scale)),
    };
}

template <typename Tag, typename Rep = std::uint64_t>
class StrongId {
public:
    constexpr StrongId() noexcept = default;
    constexpr explicit StrongId(Rep value) noexcept : value_(value) {}

    [[nodiscard]] constexpr Rep Raw() const noexcept { return value_; }
    [[nodiscard]] constexpr bool Valid() const noexcept { return value_ != 0; }

    constexpr auto operator<=>(const StrongId&) const = default;

private:
    Rep value_{0};
};

using WidgetId = StrongId<struct WidgetIdTag>;
using DeckId = StrongId<struct DeckIdTag>;
using ItemId = StrongId<struct ItemIdTag>;
using MonitorId = StrongId<struct MonitorIdTag>;
using IconKey = StrongId<struct IconKeyTag>;

struct ColorRgba {
    float r{0.0f};
    float g{0.0f};
    float b{0.0f};
    float a{1.0f};
};

} // namespace peek::core

#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace kforge::graphics {

struct Point {
    double x{}, y{};
    Point operator+(Point other) const { return {x + other.x, y + other.y}; }
    Point operator-(Point other) const { return {x - other.x, y - other.y}; }
    Point operator*(double scale) const { return {x * scale, y * scale}; }
};

inline double length(Point point) { return std::hypot(point.x, point.y); }
inline double radians(double degrees) { return degrees * std::numbers::pi / 180; }
inline Point polar(double angle, double radius) {
    return {std::cos(angle) * radius, std::sin(angle) * radius};
}
inline Point rotate(Point point, double angle) {
    return {point.x * std::cos(angle) - point.y * std::sin(angle),
            point.x * std::sin(angle) + point.y * std::cos(angle)};
}

struct Box {
    double left{std::numeric_limits<double>::infinity()}, top{left}, right{-left}, bottom{-left};
    bool empty() const { return left > right || top > bottom; }
    void add(Point p) {
        left = std::min(left, p.x);
        top = std::min(top, p.y);
        right = std::max(right, p.x);
        bottom = std::max(bottom, p.y);
    }
    void include(Box other) {
        if (other.empty()) return;
        add({other.left, other.top});
        add({other.right, other.bottom});
    }
    Box padded(double amount) const {
        return empty() ? *this : Box{left - amount, top - amount, right + amount, bottom + amount};
    }
    double width() const { return right - left; }
    double height() const { return bottom - top; }
};

struct Transform {
    Point origin{};
    double angle{};
    bool flip_y{};
    Point operator()(Point point) const {
        if (flip_y) point.y = -point.y;
        return origin + rotate(point, angle);
    }
};

}

#pragma once

// The shared geometry for hair-fitted colliders. The exporter turns the result into kinematic
// PMX bodies in the reserved hair-collider group; the viewer builds the same capsules in
// PhysicsSim::CollectColliders. Keeping the rule here means there is one definition of what
// "the hair can safely meet this collider" means, not one per renderer.

#include "core/Math.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace cardbridge::assemble {

// A capsule's core segment and radius, in the same units as the caller.
struct FitSegment {
    Vec3 a{}, b{};
    float r = 0.0f;
};

// The gap left between a hair body's surface and its fitted collider at rest. In scene units
// (metres); the exporter multiplies by the PMX scale before writing the body.
constexpr float kHairFitClearance = 0.005f;
// Colliders smaller than this are not useful as a wall; skip them rather than export a pinprick.
constexpr float kHairFitMinRadius = 0.008f;

// The least distance between the segments a-b and c-d (a segment may be a point).
inline float SegmentDistance(Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
    auto dot = [](Vec3 u, Vec3 v) { return u.x * v.x + u.y * v.y + u.z * v.z; };
    auto sub = [](Vec3 u, Vec3 v) { return Vec3{u.x - v.x, u.y - v.y, u.z - v.z}; };
    const Vec3 u = sub(b, a), v = sub(d, c), w = sub(a, c);
    const float uu = dot(u, u), vv = dot(v, v), uv = dot(u, v), uw = dot(u, w), vw = dot(v, w);
    float s = 0.0f, t = 0.0f;
    const float den = uu * vv - uv * uv;
    if (den > 1e-12f) {
        s = std::max(0.0f, std::min(1.0f, (uv * vw - vv * uw) / den));
        t = (uv * s + vw) / vv;
        if (t < 0.0f) { t = 0.0f; s = std::max(0.0f, std::min(1.0f, -uw / uu)); }
        else if (t > 1.0f) { t = 1.0f; s = std::max(0.0f, std::min(1.0f, (uv - uw) / uu)); }
    } else if (vv > 1e-12f) {
        t = std::max(0.0f, std::min(1.0f, -vw / vv));
    }
    const Vec3 p = {a.x + u.x * s, a.y + u.y * s, a.z + u.z * s};
    const Vec3 q = {c.x + v.x * t, c.y + v.y * t, c.z + v.z * t};
    const Vec3 gap = sub(p, q);
    return std::sqrt(dot(gap, gap));
}

// Radius of the hair-only twin of a collider.
//
// The game's hit spheres are sized for cloth and reach past the body surface: hair rests
// partly inside them, so meeting them makes MMD push the strand every substep (the
// born-on-contact shiver) - which is why hair used to be given mask 0 and passed through
// the body instead. A twin shrunk to the hair's rest clearance has the opposite property:
// the closest hair body's capsule sits `clearance` outside the twin at rest (no resting
// contact, so no shiver), and contact while the strand moves inward stops the body centre
// at approximately its authored distance from the original collider's axis - the authored
// drape is kept and it cannot cross the body. No bone names or per-card positions: the
// radius comes from this card's own chain geometry.
//
// `scale` converts scene units to the caller's units (12.5 for PMX, 1 for the viewer).
// Returns -1 when there is not enough clearance to make a useful collider.
inline float HairFittedRadius(Vec3 ca, Vec3 cb, float cr, const std::vector<FitSegment>& hair, float scale) {
    if (!(cr > 0.0f) || !std::isfinite(cr) || scale <= 0.0f) return -1.0f;
    float r = cr;
    const float margin = kHairFitClearance * scale;
    for (const FitSegment& h : hair) {
        if (!(h.r > 0.0f) || !std::isfinite(h.r)) continue;
        const float allowed = SegmentDistance(ca, cb, h.a, h.b) - h.r - margin;
        if (!std::isfinite(allowed)) continue;
        r = std::min(r, allowed);
    }
    if (!std::isfinite(r) || r < kHairFitMinRadius * scale) return -1.0f;
    return r;
}

} // namespace cardbridge::assemble

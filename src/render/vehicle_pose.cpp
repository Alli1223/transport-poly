#include "render/vehicle_pose.hpp"
#include "sim/private_cars.hpp"

#include "render/picking.hpp"
#include "render/terrain_mesher.hpp"
#include "render/track_renderer.hpp"
#include "sim/rail.hpp"
#include "sim/road.hpp"
#include "sim/road_path.hpp"
#include "sim/track.hpp"
#include "sim/water_path.hpp"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>

namespace tp::gfx {

namespace {

// Position and direction in the canonical frame (travelling north, entering from the south edge).
struct LocalPoint {
    glm::vec2 p;
    glm::vec2 dir;
};

LocalPoint canonical(TurnKind kind, float t) {
    constexpr float l = kLaneOffset;
    const float halfPi = glm::half_pi<float>();
    switch (kind) {
    case TurnKind::Straight: return {{0.5f + l, 1.0f - t}, {0.0f, -1.0f}};
    case TurnKind::Right: {
        // Quarter circle around the SE corner.
        const float r = 0.5f - l;
        const float phi = glm::pi<float>() + halfPi * t;
        return {{1.0f + r * std::cos(phi), 1.0f + r * std::sin(phi)}, {-std::sin(phi), std::cos(phi)}};
    }
    case TurnKind::Left: {
        // Quarter circle around the SW corner.
        const float r = 0.5f + l;
        const float phi = -halfPi * t;
        return {{r * std::cos(phi), 1.0f + r * std::sin(phi)}, {std::sin(phi), -std::cos(phi)}};
    }
    case TurnKind::UTurn: {
        // In, half circle around (0.5, 0.65), back out on the other lane.
        const float straight = 0.35f;
        const float arc = glm::pi<float>() * l;
        const float total = straight * 2.0f + arc;
        const float s = t * total;
        if (s < straight) return {{0.5f + l, 1.0f - s}, {0.0f, -1.0f}};
        if (s < straight + arc) {
            const float phi = -(s - straight) / l; // 0 .. -pi
            return {{0.5f + l * std::cos(phi), 0.65f + l * std::sin(phi)}, {std::sin(phi), -std::cos(phi)}};
        }
        const float back = s - straight - arc;
        return {{0.5f - l, 0.65f + back}, {0.0f, 1.0f}};
    }
    }
    return {{0.5f, 0.5f}, {0.0f, -1.0f}};
}

// Rotates a canonical (travelling north) point to the given travel direction.
glm::vec2 rotatePoint(glm::vec2 p, Dir travel) {
    switch (travel) {
    case Dir::N: return p;
    case Dir::E: return {1.0f - p.y, p.x};
    case Dir::S: return {1.0f - p.x, 1.0f - p.y};
    case Dir::W: return {p.y, 1.0f - p.x};
    }
    return p;
}

glm::vec2 rotateDir(glm::vec2 d, Dir travel) {
    switch (travel) {
    case Dir::N: return d;
    case Dir::E: return {-d.y, d.x};
    case Dir::S: return {-d.x, -d.y};
    case Dir::W: return {d.y, -d.x};
    }
    return d;
}

} // namespace

float roadSurfaceY(const World& w, TilePos tile, float u, float v) {
    const Tile* t = w.map.tile(tile);
    const TileCorners c = w.map.corners(tile);
    const Slope s = computeSlope(c);
    if (!t || t->type == TileType::Clear) return tileSurfaceLevel(w.map.fineCorners(tile), u, v) * kHeightStep;
    if (t->span) return t->deckHeight * kHeightStep;
    u8 pieces = allRoadPieces(*t);
    if (t->type == TileType::Depot) pieces = 0;
    Surface surf = t->type == TileType::Road || t->type == TileType::Station ? roadSurface(s, pieces)
                                                                             : buildingSurface(s);
    if (t->type == TileType::Rail) surf = railSurface(s, t->rail);
    if (surf == Surface::Ramp) return tileSurfaceLevel(c, u, v) * kHeightStep;
    return static_cast<float>(flatSurfaceLevel(s, surf == Surface::Invalid ? Surface::Foundation : surf)) *
           kHeightStep;
}

float curvedRoadY(const World& w, const RoadCurve& c, double x, double z, float edge) {
    const TilePos t{static_cast<i32>(std::floor(x)), static_cast<i32>(std::floor(z))};
    if (t == c.a || t == c.b || std::find(c.tiles.begin(), c.tiles.end(), t) != c.tiles.end())
        return roadSurfaceY(w, t, std::clamp(static_cast<float>(x - t.x), 0.0f, 1.0f), std::clamp(static_cast<float>(z - t.y), 0.0f, 1.0f));
    return std::max(edge, static_cast<float>(terrainHeightAt(w.map, x, z)));
}

namespace {

glm::vec2 edgeMid(Dir d) {
    switch (d) {
    case Dir::N: return {0.5f, 0.0f};
    case Dir::E: return {1.0f, 0.5f};
    case Dir::S: return {0.5f, 1.0f};
    case Dir::W: return {0.0f, 0.5f};
    }
    return {0.5f, 0.5f};
}

i32 segLength(const TrackSeg& s) { return trackLength(trackBetween(s.entry, s.exit)); }

// World position of the point `along` units from the entry of a track segment.
glm::dvec3 pointOnSeg(const World& w, const TrackSeg& s, double along) {
    const double len = segLength(s);
    const float t = static_cast<float>(std::clamp(along / len, 0.0, 1.0));
    const glm::vec2 p = glm::mix(edgeMid(s.entry), edgeMid(s.exit), t);
    const float y = roadSurfaceY(w, s.tile, std::clamp(p.x, 0.0f, 1.0f), std::clamp(p.y, 0.0f, 1.0f));
    return {s.tile.x + p.x, y + 0.03, s.tile.y + p.y};
}

// Point `back` units behind the (extrapolated) head; nullopt beyond the end of the trail.
std::optional<glm::dvec3> trainPoint(const World& w, const Vehicle& v, double headProgress, double back) {
    double s = headProgress - back;
    if (s >= 0.0) {
        const double l0 = segLength(v.trail.front());
        if (s <= l0 || v.ahead.empty()) return pointOnSeg(w, v.trail.front(), std::min(s, l0));
        double ahead = s - l0;
        for (const TrackSeg& seg : v.ahead) {
            const double l = segLength(seg);
            if (ahead <= l) return pointOnSeg(w, seg, ahead);
            ahead -= l;
        }
        return pointOnSeg(w, v.ahead.back(), segLength(v.ahead.back()));
    }
    double remaining = -s;
    for (usize i = 1; i < v.trail.size(); ++i) {
        const double l = segLength(v.trail[i]);
        if (remaining <= l) return pointOnSeg(w, v.trail[i], l - remaining);
        remaining -= l;
    }
    return std::nullopt;
}

} // namespace

namespace {

// Point `back` units behind the (extrapolated) head of a train on free-form track.
std::optional<glm::dvec3> freeTrackPoint(const World& w, const Vehicle& v, double head, double back) {
    if (v.runs.empty()) return std::nullopt;
    const TrackEdge* e0 = w.trackEdges.tryGet(v.runs.front().edge);
    if (!e0) return std::nullopt;
    const double s = head - back;
    if (s >= 0.0) {
        if (s <= e0->length || v.runsAhead.empty())
            return trackWorldPoint(w, *e0, v.runs.front().forward, std::min<double>(s, e0->length));
        double ahead = s - e0->length;
        for (const EdgeRun& run : v.runsAhead) {
            const TrackEdge* e = w.trackEdges.tryGet(run.edge);
            if (!e) return std::nullopt;
            if (ahead <= e->length) return trackWorldPoint(w, *e, run.forward, ahead);
            ahead -= e->length;
        }
        const EdgeRun& last = v.runsAhead.back();
        const TrackEdge* el = w.trackEdges.tryGet(last.edge);
        return el ? std::optional<glm::dvec3>(trackWorldPoint(w, *el, last.forward, el->length)) : std::nullopt;
    }
    double remaining = -s;
    for (usize i = 1; i < v.runs.size(); ++i) {
        const TrackEdge* e = w.trackEdges.tryGet(v.runs[i].edge);
        if (!e) return std::nullopt;
        if (remaining <= e->length) return trackWorldPoint(w, *e, v.runs[i].forward, e->length - remaining);
        remaining -= e->length;
    }
    return std::nullopt; // inside the depot
}

} // namespace

void trainCarPoses(const World& w, const Vehicle& v, double tickFraction, std::vector<CarPose>& out) {
    if (v.state == VehicleState::InDepot) return;
    if (v.freeTrack ? v.runs.empty() : v.trail.empty()) return;
    double head = v.progress;
    if (v.state == VehicleState::Driving && !v.stopped) head += v.speed * tickFraction;
    double offset = 0.0;
    const std::vector<u16> single{v.model};
    const std::vector<u16>& cars = v.cars.empty() ? single : v.cars;
    usize index = 0;
    for (const u16 m : cars) {
        const usize carIndex = index++;
        const double len = vehicleModel(m).length * 16.0;
        const double centre = offset + len * 0.5;
        const auto front = v.freeTrack ? freeTrackPoint(w, v, head, centre - len * 0.4) : trainPoint(w, v, head, centre - len * 0.4);
        const auto rear = v.freeTrack ? freeTrackPoint(w, v, head, centre + len * 0.4) : trainPoint(w, v, head, centre + len * 0.4);
        offset += len + 4.0;
        if (!front || !rear) continue;
        const glm::dvec3 d = *front - *rear;
        CarPose cp;
        cp.model = m;
        cp.index = carIndex;
        cp.pose.pos = (*front + *rear) * 0.5;
        cp.pose.yaw = static_cast<float>(std::atan2(-d.z, d.x));
        cp.pose.pitch = static_cast<float>(std::atan2(d.y, std::max(1e-6, std::sqrt(d.x * d.x + d.z * d.z))));
        out.push_back(cp);
    }
}

namespace {

// True when `neighbour(tile, d)` is a drivable tile meeting `tile` seamlessly at their shared edge.
bool roadEdgeMatches(const World& w, TilePos tile, Dir d) {
    const TilePos n = neighbour(tile, d);
    const Tile* nt = w.map.tile(n);
    if (!nt || (nt->type != TileType::Road && nt->type != TileType::Station && nt->type != TileType::Depot))
        return false;
    const glm::vec2 e = edgeMid(d), oe = edgeMid(opposite(d));
    return std::abs(roadSurfaceY(w, tile, e.x, e.y) - roadSurfaceY(w, n, oe.x, oe.y)) < 0.01f;
}

// Road surface height at world point `q`, seamlessly crossing into connected entry/exit neighbours
// so vehicles tilt and rise smoothly across slope transitions, hill crests and bridge approaches.
double sampleConnectedRoadY(const World& w, TilePos tile, Dir entry, Dir exit, glm::dvec2 q) {
    const TilePos t{static_cast<i32>(std::floor(q.x)), static_cast<i32>(std::floor(q.y))};
    if (t == tile) {
        return roadSurfaceY(w, tile, std::clamp(static_cast<float>(q.x - tile.x), 0.0f, 1.0f),
                            std::clamp(static_cast<float>(q.y - tile.y), 0.0f, 1.0f));
    }
    for (const Dir d : {entry, exit}) {
        if (t == neighbour(tile, d) && roadEdgeMatches(w, tile, d)) {
            return roadSurfaceY(w, t, std::clamp(static_cast<float>(q.x - t.x), 0.0f, 1.0f),
                                std::clamp(static_cast<float>(q.y - t.y), 0.0f, 1.0f));
        }
    }
    return roadSurfaceY(w, tile, std::clamp(static_cast<float>(q.x - tile.x), 0.0f, 1.0f),
                        std::clamp(static_cast<float>(q.y - tile.y), 0.0f, 1.0f));
}

glm::dvec2 curvePointAt(const RoadCurve& c, double s) {
    const std::vector<TrackSample>& sm = c.samples;
    s = std::clamp(s, 0.0, static_cast<double>(c.length));
    const auto it = std::upper_bound(sm.begin(), sm.end(), s, [](double v, const TrackSample& x) { return v < x.s; });
    const usize i = std::min(static_cast<usize>(std::max<std::ptrdiff_t>(it - sm.begin(), 1) - 1), sm.size() - 2);
    const TrackSample& a = sm[i];
    const TrackSample& b = sm[i + 1];
    const double k = std::clamp((s - a.s) / std::max(1, b.s - a.s), 0.0, 1.0);
    return glm::mix(glm::dvec2(a.p.x, a.p.z), glm::dvec2(b.p.x, b.p.z), k) / static_cast<double>(kTrackUnits);
}

// A road vehicle following a curved road rides along its centre line in the right-hand lane,
// `progress` units into its tile (a little beyond while it is about to leave the tile).
std::optional<VehiclePose> curvePose(const World& w, TilePos tile, Dir entry, Dir exit, double progress,
                                     double halfWheelbase) {
    const roadcurves::Place on = roadcurves::follow(w, tile, entry, exit);
    if (!on.curve || on.curve->samples.size() < 2) return std::nullopt;
    const RoadCurve& c = *on.curve;
    const double span = on.end() - on.begin();
    const double len = std::max(1.0, std::abs(span));
    const double s = std::clamp(on.begin() + span * (progress / len), 0.0, static_cast<double>(c.length));
    const glm::dvec2 centre = curvePointAt(c, s);
    // Symmetric heading over a short window around `s`, matching the road grid at both ends.
    constexpr double kTangentWindow = 32.0;
    const double win = std::min({kTangentWindow, s, static_cast<double>(c.length) - s});
    glm::dvec2 d;
    if (win >= 1.0) {
        d = curvePointAt(c, s + win) - curvePointAt(c, s - win);
    } else {
        const TilePos axis = dirOffset(s <= 1.0 ? c.sideA : opposite(c.sideB));
        d = glm::dvec2(static_cast<double>(axis.x), static_cast<double>(axis.y));
    }
    d = glm::length(d) > 1e-9 ? glm::normalize(d) : glm::dvec2(1.0, 0.0);
    if (!on.forward) d = -d;
    const glm::dvec2 pos = centre + glm::dvec2(-d.y, d.x) * static_cast<double>(kLaneOffset);
    // The road's surface under the vehicle, as drawn (matching buildRoadCurveMesh on the verge).
    const TilePos centreTile{static_cast<i32>(std::floor(centre.x)), static_cast<i32>(std::floor(centre.y))};
    const float centreY = roadSurfaceY(w, centreTile, std::clamp(static_cast<float>(centre.x - centreTile.x), 0.0f, 1.0f),
                                       std::clamp(static_cast<float>(centre.y - centreTile.y), 0.0f, 1.0f));
    const auto surface = [&](glm::dvec2 q) -> double {
        const TilePos qt{static_cast<i32>(std::floor(q.x)), static_cast<i32>(std::floor(q.y))};
        if (qt == c.a || qt == c.b || std::find(c.tiles.begin(), c.tiles.end(), qt) != c.tiles.end()) {
            return roadSurfaceY(w, qt, std::clamp(static_cast<float>(q.x - qt.x), 0.0f, 1.0f),
                                std::clamp(static_cast<float>(q.y - qt.y), 0.0f, 1.0f));
        }
        if (const Tile* nt = w.map.tile(qt);
            nt && (nt->type == TileType::Road || nt->type == TileType::Station || nt->type == TileType::Depot)) {
            for (const TilePos end : {c.a, c.b}) {
                for (const Dir dir : kDirs) {
                    if (qt == neighbour(end, dir) && roadEdgeMatches(w, end, dir)) {
                        return roadSurfaceY(w, qt, std::clamp(static_cast<float>(q.x - qt.x), 0.0f, 1.0f),
                                            std::clamp(static_cast<float>(q.y - qt.y), 0.0f, 1.0f));
                    }
                }
            }
        }
        return std::max(centreY, static_cast<float>(terrainHeightAt(w.map, q.x, q.y)));
    };
    const double yFront = surface(pos + d * halfWheelbase);
    const double yRear = surface(pos - d * halfWheelbase);
    VehiclePose pose;
    pose.pos = glm::dvec3(pos.x, (yFront + yRear) * 0.5 + 0.03, pos.y);
    pose.yaw = static_cast<float>(std::atan2(-d.y, d.x));
    pose.pitch = static_cast<float>(std::atan2(yFront - yRear, 2.0 * halfWheelbase));
    return pose;
}

VehiclePose roadPoseAt(const World& w, TilePos tile, Dir entry, Dir exit, double progress, double halfWheelbase) {
    if (auto onCurve = curvePose(w, tile, entry, exit, progress, halfWheelbase)) return *onCurve;
    const i32 len = pathLength(entry, exit);
    const float t = static_cast<float>(std::clamp(progress / len, 0.0, 1.0));
    const Dir travel = opposite(entry);
    const LocalPoint lp = canonical(turnKind(entry, exit), t);
    const glm::vec2 p = rotatePoint(lp.p, travel);
    const glm::vec2 d = rotateDir(lp.dir, travel);
    const glm::dvec2 worldPos(tile.x + static_cast<double>(p.x), tile.y + static_cast<double>(p.y));
    const glm::dvec2 dir(d.x, d.y);
    const double yFront = sampleConnectedRoadY(w, tile, entry, exit, worldPos + dir * halfWheelbase);
    const double yRear = sampleConnectedRoadY(w, tile, entry, exit, worldPos - dir * halfWheelbase);
    VehiclePose pose;
    pose.pos = glm::dvec3(worldPos.x, (yFront + yRear) * 0.5 + 0.03, worldPos.y);
    pose.yaw = std::atan2(-d.y, d.x);
    pose.pitch = static_cast<float>(std::atan2(yFront - yRear, 2.0 * halfWheelbase));
    return pose;
}

bool closedRoadCrossing(const World& w, TilePos pos) {
    const Tile* tile = w.map.tile(pos);
    if (!tile || tile->type != TileType::Road) return false;
    return (tile->rail && (tile->extra2 & tile->rail)) || track::crossingClosed(w, pos);
}

float headingYaw(u8 h) {
    return static_cast<float>(std::atan2(-static_cast<double>(kHeadingDY[h & 7]), static_cast<double>(kHeadingDX[h & 7])));
}

float lerpAngle(float a, float b, float t) {
    float d = std::fmod(b - a, glm::two_pi<float>());
    if (d > glm::pi<float>()) d -= glm::two_pi<float>();
    if (d < -glm::pi<float>()) d += glm::two_pi<float>();
    return a + d * t;
}

// Ships glide between tile centres, turning smoothly through each centre.
VehiclePose shipPose(const Vehicle& v, double tickFraction) {
    VehiclePose pose;
    const double len = headingLength(v.heading);
    double prog = v.progress;
    if (v.moving && v.state == VehicleState::Driving && !v.stopped) prog += v.speed * tickFraction;
    const double f = v.moving ? std::clamp(prog / len, 0.0, 1.0) : 0.0;
    pose.pos = {v.tile.x + 0.5 + kHeadingDX[v.heading & 7] * f, kWaterLevel, v.tile.y + 0.5 + kHeadingDY[v.heading & 7] * f};
    const float cur = headingYaw(v.heading);
    if (!v.moving) {
        pose.yaw = cur;
        return pose;
    }
    const float prev = headingYaw(v.prevHeading);
    const float next = v.pathIndex < v.path.size() ? headingYaw(v.path[v.pathIndex]) : cur;
    const float ff = static_cast<float>(f);
    pose.yaw = ff < 0.5f ? lerpAngle(lerpAngle(prev, cur, 0.5f), cur, ff * 2.0f)
                         : lerpAngle(cur, lerpAngle(cur, next, 0.5f), (ff - 0.5f) * 2.0f);
    return pose;
}

} // namespace

std::optional<VehiclePose> vehiclePose(const World& w, const Vehicle& v, double tickFraction) {
    if (v.info().type == VehicleType::Ship) {
        if (v.state == VehicleState::InDepot) return std::nullopt;
        return shipPose(v, tickFraction);
    }
    if (v.info().type == VehicleType::Rail) {
        std::vector<CarPose> poses;
        trainCarPoses(w, v, tickFraction, poses);
        if (poses.empty()) return std::nullopt;
        return poses.front().pose;
    }
    if (v.state == VehicleState::InDepot) return std::nullopt;
    const double halfWheelbase = tramSectionCount(v) > 1
                                     ? static_cast<double>(tramSectionLength(v)) * 0.4
                                     : std::clamp(static_cast<double>(v.info().length) / 32.0 * 0.65, 0.16, 0.24);
    TilePos tile = v.tile;
    Dir entry = v.entry, exit = v.exit;
    double progress = v.progress;
    if (v.state == VehicleState::Driving && !v.stopped) progress += v.speed * tickFraction;
    const i32 len = roadcurves::pathLength(w, tile, entry, exit);
    if (v.stopAtMiddle) {
        progress = std::min(progress, static_cast<double>(len) * 0.5);
    } else if (progress > len) {
        const VehicleType type = v.info().type;
        const auto order = targetOrder(v);
        const DepotId allow = order && order->kind == OrderKind::Depot ? order->depot : v.depot;
        const TilePos nextTile = neighbour(tile, exit);
        if (roadLinkOpen(w, tile, exit, type, allow) && !closedRoadCrossing(w, nextTile)) {
            const Dir nextEntry = opposite(exit);
            std::optional<Dir> nextExit = roadcurves::onwardSide(w, nextTile, nextEntry);
            if (!nextExit && v.pathIndex < v.path.size()) {
                const Dir planned = static_cast<Dir>(v.path[v.pathIndex] & 3);
                if (roadLinkOpen(w, nextTile, planned, type, allow)) nextExit = planned;
            }
            if (!nextExit) {
                const Dir travel = opposite(nextEntry);
                for (const Dir d : {travel, rotateCW(travel), rotateCCW(travel)}) {
                    if (roadLinkOpen(w, nextTile, d, type, allow)) {
                        nextExit = d;
                        break;
                    }
                }
            }
            if (nextExit) {
                progress -= len;
                tile = nextTile;
                entry = nextEntry;
                exit = *nextExit;
            }
        }
    }
    return roadPoseAt(w, tile, entry, exit, progress, halfWheelbase);
}

std::optional<VehiclePose> privateCarPose(const World& w, const Person& p, double fraction) {
    if (p.state != PersonState::Driving || !p.carStarted || p.carIndex >= p.carPath.size()) return std::nullopt;
    const TilePos tile = p.carPath[p.carIndex];
    const Dir entry = privatecars::entry(p), exit = privatecars::exit(p);
    const double along =
        std::clamp((w.clock.tick + fraction - p.carStepStart) / static_cast<double>(privatecars::stepTicks(w, p)), 0.0, 1.0);
    const double progress = along * static_cast<double>(roadcurves::pathLength(w, tile, entry, exit));
    return roadPoseAt(w, tile, entry, exit, progress, 0.16);
}

int tramSectionCount(const Vehicle& v) {
    return v.info().type == VehicleType::Tram ? std::clamp(int(v.info().visual) + 1, 1, 3) : 1;
}
float tramSectionLength(const Vehicle& v) {
    constexpr float lengths[]{0.85f, 1.1f, 1.35f};
    return lengths[std::clamp(int(v.info().visual), 0, 2)] / tramSectionCount(v);
}
void tramSectionPoses(const World& w, const Vehicle& v, double fraction, std::vector<VehiclePose>& out) {
    const auto front = vehiclePose(w, v, fraction);
    if (!front) return;
    out.push_back(*front);
    const int count = tramSectionCount(v);
    if (count == 1) return;
    const double section = tramSectionLength(v);
    double head = v.progress;
    if (v.state == VehicleState::Driving && !v.stopped) head += v.speed * fraction;
    if (v.stopAtMiddle) head = std::min(head, static_cast<double>(pathLength(v.entry, v.exit)) * 0.5);
    const auto roadPoint = [&](double back) {
        double s = head - back * kTrackUnits;
        TrackSeg segment{v.tile, v.entry, v.exit};
        if (s < 0)
            for (const auto& previous : v.trail) {
                segment = previous;
                s += pathLength(segment.entry, segment.exit);
                if (s >= 0) break;
            }
        // Saves made before tram articulation have no history: extend their entry tangent.
        const float t =
            static_cast<float>(std::clamp(s / double(pathLength(segment.entry, segment.exit)), 0.0, 1.0));
        const Dir travel = opposite(segment.entry);
        const auto sample = canonical(turnKind(segment.entry, segment.exit), t);
        auto p = rotatePoint(sample.p, travel);
        if (s < 0) p += rotateDir(sample.dir, travel) * static_cast<float>(s / kTrackUnits);
        const float y =
            roadSurfaceY(w, segment.tile, std::clamp(p.x, 0.0f, 1.0f), std::clamp(p.y, 0.0f, 1.0f));
        return glm::dvec3(segment.tile.x + p.x, y + 0.03, segment.tile.y + p.y);
    };
    const auto forward = [](const VehiclePose& p) {
        return glm::dvec3(std::cos(p.yaw) * std::cos(p.pitch), std::sin(p.pitch),
                          -std::sin(p.yaw) * std::cos(p.pitch));
    };
    for (int i = 1; i < count; ++i) {
        const auto& previous = out.back();
        const auto joint = previous.pos - forward(previous) * section * 0.5;
        const auto target = roadPoint((i + 0.5) * section);
        auto direction = joint - target;
        if (glm::length(direction) < 1e-6) direction = forward(previous);
        direction = glm::normalize(direction);
        VehiclePose pose;
        pose.pos = joint - direction * section * 0.5;
        pose.yaw = static_cast<float>(std::atan2(-direction.z, direction.x));
        pose.pitch = static_cast<float>(std::atan2(direction.y, std::hypot(direction.x, direction.z)));
        out.push_back(pose);
    }
}

} // namespace tp::gfx

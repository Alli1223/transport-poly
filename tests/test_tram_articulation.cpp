#include "test.hpp"
#ifdef TP_TEST_RENDERING
#include "core/serialize.hpp"
#include "render/models.hpp"
#include "render/person_pose.hpp"
#include "render/vehicle_pose.hpp"
#include "sim/road.hpp"
#include "sim/road_path.hpp"
#include "sim/world.hpp"
#include <algorithm>
#include <cmath>
using namespace tp;

namespace {
glm::dvec3 forward(const gfx::VehiclePose& p) {
    return {std::cos(p.yaw) * std::cos(p.pitch), std::sin(p.pitch), -std::sin(p.yaw) * std::cos(p.pitch)};
}
Vehicle tram(Dir exit) {
    Vehicle v;
    v.model = 6;
    v.tile = {20, 20};
    v.entry = Dir::W;
    v.exit = exit;
    v.state = VehicleState::Driving;
    v.stopped = false;
    v.speed = 3;
    v.progress = pathLength(v.entry, v.exit) / 2;
    v.trail = {{{19, 20}, Dir::W, Dir::E}, {{18, 20}, Dir::W, Dir::E}};
    return v;
}
} // namespace

TEST_CASE("trams: bodies turn independently and their couplings stay attached on both corners") {
    World w;
    for (const auto exit : {Dir::N, Dir::S}) {
        auto v = tram(exit);
        for (double fraction : {0.0, 0.5, 1.0}) {
            std::vector<gfx::VehiclePose> parts;
            gfx::tramSectionPoses(w, v, fraction, parts);
            REQUIRE(parts.size() == 3);
            CHECK(std::abs(parts.front().yaw - parts.back().yaw) > 0.1f);
            for (usize i = 1; i < parts.size(); ++i) {
                const double half = gfx::tramSectionLength(v) * 0.5;
                const auto a = parts[i - 1].pos - forward(parts[i - 1]) * half;
                const auto b = parts[i].pos + forward(parts[i]) * half;
                CHECK(glm::length(a - b) < 0.00001);
            }
        }
    }
    auto v = tram(Dir::E);
    std::vector<gfx::VehiclePose> parts;
    gfx::tramSectionPoses(w, v, 0, parts);
    for (const auto& part : parts) CHECK(std::abs(part.yaw) < 0.0001f);
}

TEST_CASE("trams: articulation follows the previous corner continuously after changing tiles") {
    World w;
    auto before = tram(Dir::N);
    before.progress = pathLength(before.entry, before.exit);
    before.stopped = true;
    auto after = before;
    after.tile = {20, 19};
    after.entry = Dir::S;
    after.exit = Dir::N;
    after.progress = 0;
    after.trail.insert(after.trail.begin(), {before.tile, before.entry, before.exit});
    std::vector<gfx::VehiclePose> a, b;
    gfx::tramSectionPoses(w, before, 0, a);
    gfx::tramSectionPoses(w, after, 0, b);
    REQUIRE(a.size() == b.size());
    for (usize i = 0; i < a.size(); ++i) {
        CHECK(glm::length(a[i].pos - b[i].pos) < 0.0001);
        CHECK(std::abs(a[i].yaw - b[i].yaw) < 0.0001f);
    }
    Vehicle saved;
    fromBytes(toBytes(after, kSaveVersion), saved, kSaveVersion);
    CHECK(saved.trail == after.trail);
    b.clear();
    gfx::tramSectionPoses(w, saved, 0, b);
    for (usize i = 0; i < a.size(); ++i) CHECK(glm::length(a[i].pos - b[i].pos) < 0.0001);
}

TEST_CASE("trams: passengers stay inside their articulated sections with glazed solid-roof bodies") {
    World w;
    const auto id = w.vehicles.create(tram(Dir::N));
    auto& v = w.vehicles[id];
    for (u32 i = 0; i < v.capacity(); ++i) {
        Person p;
        p.serial = i + 1;
        p.vehicle = id;
        p.state = PersonState::Riding;
        v.passengers.push_back(w.people.create(p));
    }
    std::vector<gfx::VehiclePose> parts;
    gfx::tramSectionPoses(w, v, 0, parts);
    for (usize i = 0; i < v.passengers.size(); ++i) {
        const auto person = gfx::personPose(w, w.people[v.passengers[i]], 0);
        REQUIRE(person);
        const auto& part = parts[i * parts.size() / v.capacity()];
        const auto d = person->pos - part.pos;
        CHECK(std::abs(glm::dot(d, forward(part))) < gfx::tramSectionLength(v) * 0.5);
        CHECK(std::abs(d.x * std::sin(part.yaw) + d.z * std::cos(part.yaw)) < 0.09);
    }
    for (int section = 0; section < 3; ++section) {
        gfx::MeshBuilder mesh;
        gfx::buildTransportModels(mesh, gfx::models::tramSection(2, section));
        REQUIRE(!mesh.vertices.empty());
        CHECK(
            std::ranges::any_of(mesh.vertices, [](const gfx::Vertex& v) { return (v.color >> 24) == 253; }));
        CHECK(std::ranges::any_of(
            mesh.vertices, [](const gfx::Vertex& v) { return v.pos.y >= 0.27f && (v.color >> 24) != 253; }));
    }
}

TEST_CASE("vehicles: road vehicles, private cars and trams transition smoothly over ramps and hill crests") {
    World w;
    for (i32 y = 0; y < 2; ++y)
        for (i32 x = 0; x < 2; ++x) w.activateChunk({x, y});
    for (i32 y = 1; y < 2 * kChunkSize; ++y)
        for (i32 x = 1; x < 2 * kChunkSize; ++x) w.map.setCornerFine(x, y, 4 * kSubLevels);
    for (i32 y = 0; y < 2 * kChunkSize; ++y)
        for (i32 x = 0; x < 2 * kChunkSize; ++x) *w.map.tile({x, y}) = Tile{};
    // Hill along y = 16: flat (10..11), ramp up (12), flat crest (13..14), ramp down (15), flat (16..17).
    for (i32 y = 15; y <= 18; ++y) {
        for (i32 x = 13; x <= 15; ++x) w.map.setCornerFine(x, y, 5 * kSubLevels);
    }
    for (i32 x = 10; x < 17; ++x) {
        REQUIRE(connectRoad(w.map, {x, 16}, Dir::E, 0, false));
        REQUIRE(connectRoad(w.map, {x, 16}, Dir::E, 0, true));
    }

    // Check continuity of position and pitch at every tile boundary along the hill for a bus.
    Vehicle bus;
    bus.model = 0;
    bus.state = VehicleState::Driving;
    bus.stopped = true;
    bus.entry = Dir::W;
    bus.exit = Dir::E;
    for (i32 x = 10; x < 17; ++x) {
        bus.tile = {x, 16};
        bus.progress = kPathStraight;
        const auto endOfTile = gfx::vehiclePose(w, bus, 0.0);
        bus.tile = {x + 1, 16};
        bus.progress = 0;
        const auto startOfNext = gfx::vehiclePose(w, bus, 0.0);
        REQUIRE(endOfTile);
        REQUIRE(startOfNext);
        CHECK(glm::length(endOfTile->pos - startOfNext->pos) < 1e-4);
        CHECK(std::abs(endOfTile->pitch - startOfNext->pitch) < 1e-4f);
    }

    // Check smooth pitch and height progression across the entire hill (no sudden snaps).
    std::optional<gfx::VehiclePose> prev;
    float maxPitchStep = 0.0f;
    bool climbed = false, descended = false;
    for (i32 x = 10; x <= 17; ++x) {
        bus.tile = {x, 16};
        for (int s = 0; s < 16; ++s) {
            bus.progress = s * 16;
            const auto cur = gfx::vehiclePose(w, bus, 0.0);
            REQUIRE(cur);
            if (cur->pitch > 0.35f) climbed = true;
            if (cur->pitch < -0.35f) descended = true;
            if (prev) maxPitchStep = std::max(maxPitchStep, std::abs(cur->pitch - prev->pitch));
            prev = cur;
        }
    }
    CHECK(climbed);
    CHECK(descended);
    CHECK(maxPitchStep < 0.09f);

    // Moving bus near a tile boundary smoothly spills into the next tile instead of freezing.
    bus.tile = {11, 16};
    bus.progress = kPathStraight - 4;
    bus.speed = 20;
    bus.stopped = false;
    const auto p0 = gfx::vehiclePose(w, bus, 0.0);
    const auto p1 = gfx::vehiclePose(w, bus, 0.5);
    const auto p2 = gfx::vehiclePose(w, bus, 1.0);
    REQUIRE(p0 && p1 && p2);
    CHECK(p1->pos.x > p0->pos.x + 0.02);
    CHECK(p2->pos.x > p1->pos.x + 0.02);

    // Articulated tram keeps all couplings joined and transitions smoothly over the ramp and crest.
    Vehicle t;
    t.model = 6;
    t.state = VehicleState::Driving;
    t.stopped = true;
    t.entry = Dir::W;
    t.exit = Dir::E;
    for (i32 x = 12; x <= 15; ++x) {
        t.tile = {x, 16};
        t.trail = {{{x - 1, 16}, Dir::W, Dir::E}, {{x - 2, 16}, Dir::W, Dir::E}};
        for (int s = 0; s <= 256; s += 64) {
            t.progress = s;
            std::vector<gfx::VehiclePose> parts;
            gfx::tramSectionPoses(w, t, 0.0, parts);
            REQUIRE(parts.size() == 3);
            for (usize i = 1; i < parts.size(); ++i) {
                const double half = gfx::tramSectionLength(t) * 0.5;
                const auto a = parts[i - 1].pos - forward(parts[i - 1]) * half;
                const auto b = parts[i].pos + forward(parts[i]) * half;
                CHECK(glm::length(a - b) < 1e-4);
            }
        }
    }
}
#endif

#include "redraw.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr double UNITS = 64;                    // Exact::z: so many to a metre
constexpr double MARGIN = 0.2;                  // steps of a race at its own speed: how much earlier than needed a picture is there
constexpr double CATCHES_UP = 1.2;              // a second: how fast the moment comes to where it should be
constexpr double LETS_GO = 0.002;               // seconds in a second: how fast a longer way to the screen is forgotten
constexpr double MOST_LATE = 6;                 // steps

// Whether it has not moved from one to the other but has been put elsewhere: more than 128 m a second, or half a turn or so in one
bool put_there(const ScenePlace &a, const ScenePlace &b, double steps)
{
    const double most = 2 * std::max(steps, 1.0), bend = std::min(0.25 * std::max(steps, 1.0), 0.6);
    for (int i = 0; i < 3; i++)
        if (std::fabs(a.place[i] - b.place[i]) > most)
            return true;
    for (int i = 0; i < 9; i++)
        if (std::fabs(a.turn[i] - b.turn[i]) > bend)
            return true;
    return false;
}
bool same(const ScenePlace &a, const ScenePlace &b) { return !memcmp(&a, &b, sizeof a); }

ScenePlace mix(const ScenePlace &a, const ScenePlace &b, double way)
{
    ScenePlace to;
    for (int i = 0; i < 3; i++)
        to.place[i] = a.place[i] + (b.place[i] - a.place[i]) * way;
    for (int i = 0; i < 9; i++)
        to.turn[i] = a.turn[i] + (b.turn[i] - a.turn[i]) * way;
    return to;
}

// ---- matrices by rows -------------------------------------------------------------
void times(const double *a, const double *b, double *to)
{
    double r[9];
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++)
            r[3 * i + k] = a[3 * i] * b[k] + a[3 * i + 1] * b[3 + k] + a[3 * i + 2] * b[6 + k];
    memcpy(to, r, sizeof r);
}
void times_vector(const double *a, const double *v, double *to)
{
    double r[3];
    for (int i = 0; i < 3; i++)
        r[i] = a[3 * i] * v[0] + a[3 * i + 1] * v[1] + a[3 * i + 2] * v[2];
    memcpy(to, r, sizeof r);
}
bool inverse(const double *m, double *to)
{
    double r[9] = {m[4] * m[8] - m[5] * m[7], m[2] * m[7] - m[1] * m[8], m[1] * m[5] - m[2] * m[4],
                   m[5] * m[6] - m[3] * m[8], m[0] * m[8] - m[2] * m[6], m[2] * m[3] - m[0] * m[5],
                   m[3] * m[7] - m[4] * m[6], m[1] * m[6] - m[0] * m[7], m[0] * m[4] - m[1] * m[3]};
    const double all = m[0] * r[0] + m[1] * r[3] + m[2] * r[6];
    if (std::fabs(all) < 1e-6)
        return false;
    for (int i = 0; i < 9; i++)
        to[i] = r[i] / all;
    return true;
}
void sideways(const double *m, double *to)
{
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++)
            to[3 * i + k] = m[3 * k + i];
}

// How far from its own the camera of a picture may be moved: 1 all the way to `to`, less if at the edges too much would come into the view that was
// not in it. What is drawn to the sides is mostly enough (SceneView::shown_width), but not when a camera rolls, as some of a replay's do: then a
// corner stays empty for a refresh. That is seen far less than a camera that stops for each second refresh while the cars go on, so a good deal
// is allowed. Tried for places far away and at 12 m.
double reach_of(const SceneView &from, const ScenePlace &to)
{
    constexpr double SPARE = 160;               // pixels of 320 x 240
    const auto inside = [&](double way) {
        const ScenePlace at = mix(from.at, to, way);
        double back[9], turn[9], away[3];
        if (!inverse(at.turn, back))
            return true;
        times(from.at.turn, back, turn);
        for (int i = 0; i < 3; i++)
            away[i] = at.place[i] - from.at.place[i];
        times_vector(from.at.turn, away, away);
        for (int i = 0; i < 6; i++) {
            const double x = i % 2 ? 1 : -1, y = i / 2 - 1;     // the corners, and the middles of the sides
            for (double depth : {12.0, 100000.0}) {
                double p[3] = {x * from.x / (from.lens * from.shown_width) * depth, y * from.y / from.lens * depth, depth}, was[3];
                times_vector(turn, p, was);
                for (int k = 0; k < 3; k++)
                    was[k] += away[k];
                if (was[2] <= 0 || std::fabs(was[0]) * from.lens * from.width > (from.x + SPARE) * was[2] || std::fabs(was[1]) * from.lens > (from.y + SPARE) * was[2])
                    return false;
            }
        }
        return true;
    };
    if (inside(1))
        return 1;
    double least = 0, most = 1;
    for (int i = 0; i < 6; i++)
        (inside((least + most) / 2) ? least : most) = (least + most) / 2;
    return least;
}
}

// ---- the moment -------------------------------------------------------------------
void Between::restart()
{
    count_ = heard_ = 0;
    now_ = -1;
    fresh_ = true;
}

void Between::add(const Scene &s)
{
    if (s.step < 0)
        return restart();
    if (count_ && (s.anew || s.step < node(count_ - 1).scene.step))
        restart();
    if (count_ && s.steps_a_second != node(count_ - 1).scene.steps_a_second)
        heard_ = 0;
    late_[heard_++ % HEARD] = s.time * s.steps_a_second - (double)s.step;
    Node n;
    n.scene = s;
    if (count_) {
        const Node &before = node(count_ - 1);
        const double steps = (double)(s.step - before.scene.step);
        bool cut = false;
        for (int i = 0; i < 2; i++) {
            const SceneView &a = before.scene.view[i], &b = s.view[i];
            cut |= n.cut[i] = a.there != b.there || a.kind != b.kind || put_there(a.at, b.at, steps) || (s.stands && !same(a.at, b.at));
        }
        if (!cut && !s.stands && (!s.turned || steps == 0))
            return;                             // its turns are those of the one before; or a slow replay draws the same step again
        for (int i = 0; i < s.cars; i++)
            n.car_cut[i] = i >= before.scene.cars || put_there(before.scene.car[i], s.car[i], steps);
        if (steps == 0) {                       // the race stands: this one in place of the last
            n.cut[0] |= before.cut[0], n.cut[1] |= before.cut[1];
            count_--;
        }
    }
    if (count_ == KEPT)
        first_ = (first_ + 1) % KEPT, count_--;
    nodes_[(first_ + count_++) % KEPT] = n;
}

int Between::first_after(int64_t step) const
{
    int i = 0;
    while (i < count_ && node(i).scene.step <= step)
        i++;
    return i;
}

// A picture has all that comes nearer, but nothing beside it that comes into the view when the camera goes back. So each is moved on in time, but that
// of a camera that goes back is moved back. Not over a cut.
double Between::early(const Scene &s, int64_t before) const
{
    const int own = first_after(s.step) - 1;
    if (own < 1 || node(own).scene.step <= before || node(own).cut[0] || node(own).cut[1])
        return 0;
    double forward = 0;
    for (int v = 0; v < 2; v++)
        if (s.view[v].there)
            for (int i = 0; i < 3; i++)
                forward += (node(own).scene.view[v].at.place[i] - node(own - 1).scene.view[v].at.place[i]) * s.view[v].at.turn[6 + i];
    return forward < 0 ? std::min((double)(s.step - before), 2.0) : 0;
}

bool Between::due(const Scene &s, int64_t before) const
{
    return s.step < 0 || s.anew || !count_ || s.step <= before || now_ >= (double)s.step - early(s, before) - 1e-6;
}

double Between::moment(double time, double now)
{
    if (!count_)
        return now_ = -1;
    const Scene &last = node(count_ - 1).scene;
    const double latest = (double)last.step, a_step = last.steps_a_second;
    const double went = fresh_ ? 0 : std::clamp(time - time_, 0.0, 0.25);
    time_ = time;
    const double ahead = std::clamp(time - now, 0.0, 0.1);
    ahead_ = fresh_ ? ahead : std::max(ahead, ahead_ - went * LETS_GO);
    if (fresh_)
        fresh_ = false, waits_ = true, now_ = latest;
    // Late ones count, but not each that is: the moment is where nine of ten are in time.
    double late[HEARD];
    const int heard = std::min(heard_, HEARD), most = heard * 9 / 10;
    std::copy(late_, late_ + heard, late);
    std::nth_element(late, late + most, late + heard);
    const double soonest = *std::min_element(late, late + heard), usual = std::min(late[most], soonest + MOST_LATE);
    const double gap = count_ > 1 ? std::clamp((double)(last.step - node(count_ - 2).scene.step), 1.0, 4.0) : 2;
    const double target = (time - ahead_) * a_step - usual - gap - MARGIN * a_step / 64;
    if (waits_) {
        waits_ = target < now_;
        now_ = std::max(now_, target);
    } else {
        now_ += went * a_step;
        now_ += (target - now_) * std::min(went * CATCHES_UP, 1.0);
        if (target - now_ > 4 * gap)
            now_ = target;
    }
    now_ = std::clamp(now_, latest - 6 * gap, latest);
    behind_ = time * a_step - soonest - now_;
    return now_;
}

bool Between::stands(double time) const
{
    if (!count_)
        return true;
    const Scene &last = node(count_ - 1).scene;
    return now_ >= (double)last.step && time - last.time > 0.1;
}

void Between::at(const Scene &s, double moment, Shown &to) const
{
    to.between = false, to.short_of = 0;
    for (int v = 0; v < 2; v++) {
        to.view[v] = s.view[v];
        std::copy(s.car, s.car + MOST_CARS, to.car[v]);
    }
    const int own = first_after(s.step) - 1;
    if (s.step < 0 || own < 0)
        return;
    for (int v = 0; v < 2; v++) {
        if (!s.view[v].there || !node(own).scene.view[v].there || node(own).scene.view[v].kind != s.view[v].kind ||
            (node(own).scene.step == s.step && (s.stands ? !same(node(own).scene.view[v].at, s.view[v].at) : put_there(node(own).scene.view[v].at, s.view[v].at, 0))))
            continue;                           // that is another camera
        // from the picture's own to the two that the moment lies between, but not beyond a cut: up to that it goes on as it did before
        const auto find = [&](auto cut, int &a, int &b) {
            a = b = own;
            if (moment >= (double)node(own).scene.step) {
                while (b + 1 < count_ && !cut(b + 1) && (b == own || (double)node(b).scene.step < moment))
                    a = b++;
                if (b == own && own + 1 < count_ && own > 0 && !cut(own))
                    a = own - 1;
            } else {
                while (a > 0 && !cut(a) && (double)node(a).scene.step > moment)
                    b = a--;
            }
            const double from = (double)node(a).scene.step, till = (double)node(b).scene.step;
            return till > from ? std::clamp((moment - from) / (till - from), 0.0, std::max(1.0, 1 + 2 / (till - from))) : 0;
        };
        int a, b;
        double way = find([&](int i) { return node(i).cut[v]; }, a, b);
        to.between |= way > 0 && way < 1;
        ScenePlace &camera = to.view[v].at;
        camera = mix(node(a).scene.view[v].at, node(b).scene.view[v].at, way);
        if (const double reach = reach_of(s.view[v], camera); reach < 1)
            camera = mix(s.view[v].at, camera, reach), to.short_of++;
        for (int i = 0; i < s.cars && i < node(own).scene.cars; i++) {
            way = find([&](int k) { return node(k).car_cut[i] || i >= node(k).scene.cars; }, a, b);
            to.car[v][i] = mix(node(a).scene.car[i], node(b).scene.car[i], way);
        }
    }
}

// ---- a point ------------------------------------------------------------------------
Moved redraw_move(const Scene &s, const Between::Shown &shown, uint16_t owner, bool sky)
{
    Moved m;
    const int v = (owner & 0xFF) - 1, car = (owner >> 8) - 1;
    if (v < 0 || v > 1 || !s.view[v].there || !(s.view[v].lens > 0))
        return m;
    const SceneView &from = s.view[v], &to = shown.view[v];
    const bool turns = !same(from.at, to.at), drives = !sky && car >= 0 && car < s.cars && !same(s.car[car], shown.car[v][car]);
    if (!turns && !drives && from.width == from.shown_width)
        return m;
    // before the camera, then: turn * place + move, in units of depth
    double turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, move[3] = {};
    if (turns || drives) {
        double back[9], world[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, away[3];
        if (!inverse(from.at.turn, back))
            return m;
        for (int i = 0; i < 3; i++)
            away[i] = from.at.place[i] - to.at.place[i];
        if (drives) {
            // a car's point is its place and so much of each of its own directions
            double was[9], is[9], undo[9], arm[3], turned[3];
            sideways(s.car[car].turn, was), sideways(shown.car[v][car].turn, is);
            if (inverse(was, undo)) {
                times(is, undo, world);
                for (int i = 0; i < 3; i++)
                    arm[i] = from.at.place[i] - s.car[car].place[i];
                times_vector(world, arm, turned);
                for (int i = 0; i < 3; i++)
                    away[i] = shown.car[v][car].place[i] + turned[i] - to.at.place[i];
            }
        }
        times(to.at.turn, world, turn);
        times(turn, back, turn);
        if (!sky) {
            times_vector(to.at.turn, away, move);
            for (double &d : move)
                d *= UNITS;
        }
    }
    // and in pixels times the depth
    const double lens[3] = {(double)from.lens * from.width, from.lens, 1}, large[3] = {(double)from.lens * from.shown_width, from.lens, 1};
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 3; k++)
            m.turn[3 * i + k] = (float)(large[i] * turn[3 * i + k] / lens[k]);
        m.move[i] = (float)(large[i] * move[i]);
    }
    m.still = false;
    return m;
}

namespace {
constexpr float NEAREST = 4;                    // units of depth before the camera, 6 cm

struct Point { float x, y, z, r, g, b, u, v, haze; };
Point halfway(const Point &a, const Point &b)   // where the side from a to b comes to NEAREST
{
    const float t = (NEAREST - a.z) / (b.z - a.z);
    const auto mix = [t](float p, float q) { return p + (q - p) * t; };
    return {mix(a.x, b.x), mix(a.y, b.y), NEAREST, mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b), mix(a.u, b.u), mix(a.v, b.v), mix(a.haze, b.haze)};
}
void put_places(const GpuStyle &s, GpuVertex &v, float x, float y, float z)
{
    v.x = (int16_t)std::clamp(std::floor(x), -4096.0f, 4096.0f), v.y = (int16_t)std::clamp(std::floor(y), -4096.0f, 4096.0f);
    v.exact.x = x, v.exact.y = y, v.exact.z = s.whole ? 0 : z;
}
}

void redraw_polygon(GpuBackend &to, const GpuStyle &s, const GpuVertex *v, int count, const Moved &m, float middle_x, float middle_y)
{
    GpuVertex moved[4];
    float at[4][3], nearest = 1e30f;
    for (int i = 0; i < count; i++) {
        moved[i] = v[i];
        const float z = v[i].exact.z;
        if (m.still) {
            if (s.whole)
                moved[i].exact.z = 0;
            at[i][0] = (v[i].exact.x - middle_x) * z, at[i][1] = (v[i].exact.y - middle_y) * z, at[i][2] = z;
        } else {
            const float x = (v[i].exact.x - middle_x) * z, y = (v[i].exact.y - middle_y) * z;
            for (int k = 0; k < 3; k++)
                at[i][k] = m.turn[3 * k] * x + m.turn[3 * k + 1] * y + m.turn[3 * k + 2] * z + m.move[k];
        }
        nearest = std::min(nearest, at[i][2]);
    }
    if (nearest >= NEAREST || (m.still && (nearest > 0 || s.whole))) {
        for (int i = 0; i < count && !m.still; i++)
            put_places(s, moved[i], at[i][0] / at[i][2] + middle_x, at[i][1] / at[i][2] + middle_y, at[i][2]);
        return count == 4 ? to.quad(s, moved) : to.triangle(s, moved);
    }
    for (int first = 0; first + 3 <= count; first++) {
        Point points[4];
        int n = 0;
        const auto point = [&](int i) {
            const GpuVertex &p = v[first + i % 3];
            const float *a = at[first + i % 3];
            return Point{a[0], a[1], a[2], (float)p.r, (float)p.g, (float)p.b, (float)(p.u * 256 + p.exact.u), (float)(p.v * 256 + p.exact.v), (float)p.haze};
        };
        for (int i = 0; i < 3; i++) {
            const Point a = point(i), b = point(i + 1);
            if (a.z >= NEAREST)
                points[n++] = a;
            if ((a.z >= NEAREST) != (b.z >= NEAREST))
                points[n++] = halfway(a, b);
        }
        for (int i = 1; i + 1 < n; i++) {
            GpuVertex part[3];
            const Point *of[3] = {&points[0], &points[i], &points[i + 1]};
            for (int k = 0; k < 3; k++) {
                const Point &p = *of[k];
                GpuVertex &q = part[k] = v[first];
                q.r = (uint8_t)std::lround(p.r), q.g = (uint8_t)std::lround(p.g), q.b = (uint8_t)std::lround(p.b), q.haze = (uint8_t)std::lround(p.haze);
                const int tu = (int)std::lround(p.u), tv = (int)std::lround(p.v);
                q.u = (uint8_t)std::clamp(tu >> 8, 0, 255), q.v = (uint8_t)std::clamp(tv >> 8, 0, 255);
                q.exact.u = (int16_t)(tu - q.u * 256), q.exact.v = (int16_t)(tv - q.v * 256);
                put_places(s, q, p.x / p.z + middle_x, p.y / p.z + middle_y, p.z);
            }
            to.triangle(s, part);
        }
    }
}

float redraw_wider(const SceneView &before, const SceneView &now)
{
    constexpr double LEAST = 0.004, MOST = 0.25;                // radians
    const double *a = before.at.turn, *b = now.at.turn;
    if (!before.there || !now.there || !(now.lens > 0))
        return 1.02f;
    const double side = b[6] * a[0] + b[7] * a[1] + b[8] * a[2], ahead = b[6] * a[6] + b[7] * a[7] + b[8] * a[8];
    const double turned = std::min(std::fabs(std::atan2(side, ahead)) * 1.3 + LEAST, MOST), half = now.x / (now.lens * now.shown_width);
    // rolled: a corner comes in from the side by so much of the picture's height
    const double rolled = std::fabs(b[3] * a[0] + b[4] * a[1] + b[5] * a[2]) * 1.3 * now.y / now.lens;
    return (float)std::min((std::tan(std::atan(half) + turned) + rolled) / half, 1.35);
}

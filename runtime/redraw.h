// More pictures than the game draws. The game draws a race 32 times a second, at every second one of its 64 steps, and knows of nothing else. The
// thread that draws (gpu_queue.h) shows such a picture several times, with the camera and the cars moved on to where they are at the time of
// each: a point on the screen with its depth is a place in the world, and from there it goes back to the screen. For that the game's picture
// comes with where all of it was (Scene). The last ones are kept, and what is shown lies between two of them, a little more than one ago.
#pragma once
#include <cstdint>
#include <vector>

#include "gpu.h"

// ---- where things were ----------------------------------------------------------
constexpr int MOST_CARS = 17;                   // with the ghost
struct ScenePlace {
    double place[3] = {};                       // in m
    double turn[9] = {};                        // by rows
};
struct SceneView {
    bool there = false;
    int32_t kind = 0;                           // which of its cameras
    ScenePlace at;                              // turn: from the world to the GTE's x (right), y (down) and z
    float lens = 0, x = 0, y = 0;               // the GTE's H and the middle of the picture
    float width = 1, shown_width = 1;           // of the points against 4:3: as they are in the picture, and as they are to be shown
    float sky = 0;                              // the H that the sky was drawn with, if not the same: the game has it no larger than 700
};
struct Scene {
    int64_t step = -1;                          // the race's step that the picture is of; -1: of none, it is shown as it is
    double steps_a_second = 64;
    double time = 0;                            // when it was made, in seconds
    bool anew = false;                          // nothing goes on from the one before
    bool turned = true;                         // all have turned since the last one: the game does that at every second step only
    bool stands = false;                        // a replay is stopped: only the camera may be another one
    int cars = 0;
    SceneView view[2];                          // for one player or two
    ScenePlace car[MOST_CARS];                  // turn: the car's own directions in the world
};

// ---- the owner of a point: Exact::owner -------------------------------------------
// 0: it stays where it is on the screen. Else the player whose view it is in, 1 or 2, and what it moves with.
constexpr uint16_t owner_of(int view, int car = -1) { return (uint16_t)((view + 1) | (car + 1) << 8); }

// What becomes of a point: x, y in pixels from the middle of the picture, z its depth
struct Moved {
    bool still = true;                          // nothing at all
    float turn[9] = {}, move[3] = {};
};

// The last pictures, and the moment that is shown.
class Between {
public:
    void add(const Scene &s);
    void restart();
    // The moment, in steps, to show in a picture that is seen at `time` and is drawn at `now`, some refreshes before. What the game has not told of by
    // then cannot be in it. To be asked for in the order of the times.
    double moment(double time, double now);
    bool stands(double time) const;             // the game makes no new ones just now, and the last one has been reached
    // Whether the moment has come from which this picture is the one to show
    // in place of the one of `before`
    bool due(const Scene &s, int64_t before) const;
    double early(const Scene &s, int64_t before) const;     // so many steps before its own
    // Where the cameras and the cars are at the moment for a picture made at `s`
    struct Shown {
        Shown() {}
        Shown(const Scene &s) : view{s.view[0], s.view[1]} { for (auto &c : car) for (int i = 0; i < MOST_CARS; i++) c[i] = s.car[i]; }
        SceneView view[2];
        ScenePlace car[2][MOST_CARS];           // for each view, as one may have changed its camera
        bool between = false;                   // it is not one of the game's own
        int short_of = 0;                       // views that could not be moved all the way
    };
    void at(const Scene &s, double moment, Shown &to) const;
    // How many steps the picture shown is behind the game's steps, for the log
    double behind() const { return behind_; }
    double now() const { return now_; }

private:
    static constexpr int KEPT = 8, HEARD = 48;
    struct Node { Scene scene; bool cut[2] = {}, car_cut[MOST_CARS] = {}; };        // cut: it does not go on from the one before
    const Node &node(int i) const { return nodes_[(first_ + i) % KEPT]; }
    Node nodes_[KEPT];
    int first_ = 0, count_ = 0;
    double late_[HEARD];                        // when each came, in steps, less its own step
    int heard_ = 0;
    int first_after(int64_t step) const;        // the first node after that step
    double now_ = -1, time_ = 0, ahead_ = 0, behind_ = 0;     // ahead_: from the drawing to the screen, in seconds
    bool fresh_ = true, waits_ = false;         // waits_: the moment stays till it is as far behind as it has to be
};

// The way of the points with that owner from the picture made at `s` to what is shown. sky: it is too far for the camera's place to matter.
Moved redraw_move(const Scene &s, const Between::Shown &shown, uint16_t owner, bool sky);

// The polygons of a picture, for moving them all again and again: only what that needs, side by side, and what can be known before. What comes out is
// the same as by redraw_polygon().
class Herd {
public:
    // Polygons one after another that go the same way and have the same clip
    struct Run {
        int from, to;
        uint16_t owner;
        bool sky;
        float middle_x, middle_y;
        float x0, y0, x1, y1;           // the clip, the last two past the end
    };
    struct One { const GpuStyle *style; const GpuVertex *v; int count; bool seen; };
    void clear() { runs_.clear(), ones_.clear(), points_.clear(), sides_.clear(); }
    // middle: as for redraw_polygon(). seen: false if the picture shown has nothing of it. fresh: a run ends before it
    void add(const GpuStyle &s, const GpuVertex *v, int count, float middle_x, float middle_y, bool seen, bool fresh);
    int size() const { return (int)ones_.size(); }
    const One &one(int i) const { return ones_[(size_t)i]; }
    const std::vector<Run> &runs() const { return runs_; }
    // Of those of a run from `from` on, before `to`: what is to be done with each, and where it is then
    void move(const Run &r, const Moved &m, int from, int to, GpuHow *how, GpuCorners *at) const;

private:
    enum Side : uint8_t { ALWAYS, NEVER, BY_HAND, PLUS, MINUS, FIRST, FIRST_BACK, SECOND, SECOND_BACK, AWAY = 128 };
    std::vector<Run> runs_;
    std::vector<One> ones_;
    std::vector<GpuCorners> points_;
    std::vector<uint8_t> sides_;        // Side: which way round it has to be on the screen to be seen
};

// How many times as much a view should show to the sides, for a camera that has turned from `before` to `now` and goes on like that.
float redraw_wider(const SceneView &before, const SceneView &now);

// Moves a triangle or a quad (0 1 2 and 1 2 3) of the picture and gives it to the backend, cut off where it would come behind the camera.
void redraw_polygon(GpuBackend &to, const GpuStyle &s, const GpuVertex *v, int count, const Moved &m, float middle_x, float middle_y);

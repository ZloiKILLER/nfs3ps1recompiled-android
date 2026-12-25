#include "gpu_queue.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <type_traits>

namespace {
constexpr size_t MOST = 4 << 20;            // a tape this long is handed over before its picture is complete: menus that load a lot
constexpr size_t whole(size_t bytes) { return (bytes + 3) & ~size_t(3); }

struct Area { int x, y, w, h; };
struct Fill { Area area; uint32_t colour; };
struct Copy { int from_x, from_y; Area to; };
struct Read { Area area; uint16_t *pixels; };
struct Rect { GpuVertex corner; int w, h; };
struct Line { GpuVertex a, b; };
struct Triangle { GpuVertex v[3]; };
struct Quad { GpuVertex v[4]; };
struct Squeeze { float width, still; };

double ms_since(std::chrono::steady_clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}
}

GpuQueue::Tape::~Tape() { free(at); }

uint8_t *GpuQueue::Tape::more(size_t bytes)
{
    if (size + bytes > room) {
        const size_t larger = (size + bytes) * 2;
        uint8_t *to = (uint8_t *)realloc(at, larger);
        if (!to)
            abort();
        at = to, room = larger;
    }
    uint8_t *to = at + size;
    size += bytes;
    return to;
}

template <typename T> void GpuQueue::put(Kind kind, const T &what)
{
    static_assert(std::is_trivially_copyable<T>::value, "");
    uint8_t *to = mine_->more(4 + whole(sizeof what));
    memcpy(to, &kind, 4);
    memcpy(to + 4, &what, sizeof what);
}

// Most primitives are drawn like the one before.
void GpuQueue::style(const GpuStyle &s)
{
    if (styled_ && !memcmp(&s, &last_, sizeof s))
        return;
    memcpy(&last_, &s, sizeof s);           // with what lies between its fields, or the comparison would never agree
    styled_ = true;
    put(STYLE, last_);
}

GpuQueue::~GpuQueue() { stop(); }

bool GpuQueue::start(Calls calls)
{
    if (running_)
        return true;
    calls_ = std::move(calls);
    leave_ = false;
    busy_ = true;                           // until begin() is done
    bool able = false;
    try {
        thread_ = std::thread([this, &able] {
            able = calls_.begin();
            const bool go = able;           // the caller's `able` may be gone as soon as it knows
            {
                std::lock_guard<std::mutex> lock(lock_);
                busy_ = false;
            }
            turn_.notify_all();
            if (go)
                work();
        });
    } catch (const std::system_error &) {
        busy_ = false;
        return false;
    }
    {
        std::unique_lock<std::mutex> lock(lock_);
        turn_.wait(lock, [this] { return !busy_; });
    }
    if (!able)
        thread_.join();
    parted_ = able;                         // a picture may have been begun
    return running_ = able;
}

void GpuQueue::stop()
{
    if (!running_)
        return;
    if (mine_->size)
        hand(nullptr);
    finish();
    {
        std::lock_guard<std::mutex> lock(lock_);
        leave_ = true;
    }
    turn_.notify_all();
    thread_.join();
    running_ = rests_ = false;
    kept_ = nullptr;
    between_.restart();
}

void GpuQueue::alone(bool on)
{
    if (!on && alone_ && mine_->size)
        hand(nullptr);
    alone_ = on;
    kept_ = nullptr;
    between_.restart();
}

// Until nothing waits and nothing is being drawn. The lock is held after it.
void GpuQueue::settle(std::unique_lock<std::mutex> &lock)
{
    wanted_++, settling_++;
    turn_.notify_all();
    turn_.wait(lock, [this] { return !waiting_ && !busy_; });
    wanted_--, settling_--;
}

void GpuQueue::finish()
{
    if (!running_)
        return;
    std::unique_lock<std::mutex> lock(lock_);
    rests_ = true;
    settle(lock);
}

void GpuQueue::go_on()
{
    {
        std::lock_guard<std::mutex> lock(lock_);
        rests_ = false;
    }
    turn_.notify_all();
}

// What is not to be kept is drawn before this comes back to the same place again: nothing is to wait for it longer than one picture.
void GpuQueue::hand(const Picture *p)
{
    const auto from = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(lock_);
    if (alone_) {
        if (waiting_)
            take(), repeat(*kept_);
    } else if (p && p->kept) {
        wanted_++;
        turn_.notify_all();
        turn_.wait(lock, [this] { return !second_ && !other_; });
        wanted_--;
    } else {
        settle(lock);
        if (p)
            kept_ = nullptr, between_.restart();
    }
    parted_ = !p;
    mine_->shows = p;
    mine_->picture = p ? *p : Picture();
    mine_->picture.game_ms = ms_since(from);
    (waiting_ ? second_ : waiting_) = mine_;
    for (Tape &t : tapes_)
        if (&t != waiting_ && &t != second_ && &t != kept_)
            mine_ = &t;
    if (alone_ && !(p && p->kept)) {
        repeat(*waiting_);
        waiting_ = nullptr;
        if (p)
            kept_ = nullptr, between_.restart();
    }
    rests_ = false;
    lock.unlock();
    turn_.notify_all();
    mine_->size = 0;
    styled_ = false;
}

void GpuQueue::picture(const Picture &p)
{
    if (taped())
        hand(&p);
}

void GpuQueue::note(const Scene &s)
{
    if (!taped())
        return;
    std::lock_guard<std::mutex> lock(lock_);
    between_.add(s);
}

void GpuQueue::keep(const Picture &p, const Scene &s)
{
    if (!taped())
        return;
    if (parted_) {
        hand(nullptr);
        parted_ = false;
        return;
    }
    Picture kept = p;
    kept.kept = true;
    mine_->scene = s;
    hand(&kept);
}

// What waited is the kept one now.
void GpuQueue::take() { kept_ = waiting_, waiting_ = second_, second_ = nullptr; }

// Takes the next picture if its time has come, or somebody waits for that. False: there is nothing new to draw.
bool GpuQueue::next_picture(When time, std::unique_lock<std::mutex> &lock)
{
    const double moment = between_.moment(time.seen, time.now);
    const bool first = waiting_ && (!kept_ || wanted_ || between_.due(waiting_->scene, kept_->scene.step));
    if (first)
        take();
    if (!kept_ || (!first && (rests_ || settling_ || between_.stands(time.now))))
        return false;
    between_.at(kept_->scene, moment, shown_);
    Picture p = kept_->picture;
    p.first = first, p.behind = between_.behind();
    busy_ = true;
    lock.unlock();
    if (first)
        turn_.notify_all();
    const auto from = std::chrono::steady_clock::now();
    repeat(*kept_, first, &shown_);
    p.idle_ms = idle_, p.drawn_ms = drawn_ + ms_since(from);
    idle_ = drawn_ = 0;
    if (calls_.show)
        calls_.show(p);
    lock.lock();
    busy_ = false;
    lock.unlock();
    turn_.notify_all();
    lock.lock();
    return true;
}

bool GpuQueue::refresh(double time)
{
    std::unique_lock<std::mutex> lock(lock_);
    next_picture({time, time}, lock);
    return kept_;
}

bool GpuQueue::compare(const std::function<void(const GpuDisplay &, const Scene &, bool)> &seen, int clear)
{
    if (!alone_ || !kept_ || !waiting_)
        return false;
    clear_ = clear;
    Between::Shown to;
    const bool back = between_.early(waiting_->scene, kept_->scene.step) > 0;
    const Tape &one = back ? *waiting_ : *kept_, &other = back ? *kept_ : *waiting_;
    repeat(*waiting_);
    between_.at(one.scene, (double)other.scene.step, to);
    repeat(one, false, &to);
    seen(one.display, waiting_->scene, true);
    repeat(other, false);
    seen(other.display, waiting_->scene, false);
    clear_ = -1;
    return true;
}

void GpuQueue::work()
{
    std::unique_lock<std::mutex> lock(lock_);
    for (;;) {
        auto from = std::chrono::steady_clock::now();
        turn_.wait(lock, [this] { return waiting_ || leave_ || (kept_ && !rests_ && !settling_); });
        if (!waiting_ && leave_)
            break;
        if (waiting_ && !waiting_->picture.kept) {
            Tape *tape = waiting_;
            waiting_ = second_, second_ = nullptr;
            busy_ = other_ = true;
            lock.unlock();
            idle_ += ms_since(from);
            from = std::chrono::steady_clock::now();
            repeat(*tape);
            drawn_ += ms_since(from);
            if (tape->shows) {
                Picture p = tape->picture;
                p.idle_ms = idle_, p.drawn_ms = drawn_;
                idle_ = drawn_ = 0;
                calls_.show(p);
            }
            lock.lock();
            busy_ = other_ = false;
            turn_.notify_all();
            continue;
        }
        lock.unlock();
        const When time = calls_.next();
        idle_ += ms_since(from);
        lock.lock();
        if (!waiting_ || waiting_->picture.kept)    // the race may have ended in the meantime, and a menu is not to be kept
            next_picture(time, lock);
    }
    lock.unlock();
    calls_.end();
}

namespace {
bool meets(const GpuDisplay &d, int x0, int y0, int x1, int y1) { return x0 < d.x + d.w && x1 > d.x && y0 < d.y + d.h && y1 > d.y; }
}

// shown: where the cameras and the cars are to be, for a picture that is kept. All that is not first is only the drawing into the picture itself.
void GpuQueue::repeat(const Tape &tape, bool first, const Between::Shown *shown)
{
    Between::Shown own;
    if (!shown && tape.picture.kept)
        own = Between::Shown(tape.scene), shown = &own;
    const GpuStyle *style = nullptr;
    const uint8_t *p = tape.at, *const end = tape.at + tape.size;
    const auto next = [&p](size_t bytes) { const uint8_t *was = p; p += whole(bytes); return was; };
    bool seen = true;                       // what has this style is drawn into the picture
    // the ways of the points, as they are asked for: by the view, the car and whether it is the sky
    Moved ways[2][MOST_CARS + 1][2];
    bool known[2][MOST_CARS + 1][2] = {};
    const auto polygon = [&](const GpuVertex *v, int count) {
        const uint16_t owner = v[0].exact.owner;
        if (clear_ >= 0 && !owner && count == 4 && !style->textured && !style->semi && (v[3].x - v[0].x) * (v[3].y - v[0].y) > tape.display.w * tape.display.h / 3) {
            GpuVertex marked[4] = {v[0], v[1], v[2], v[3]};
            for (GpuVertex &m : marked)
                m.r = (uint8_t)(clear_ << 3), m.g = (uint8_t)((clear_ >> 5 & 31) << 3), m.b = (uint8_t)((clear_ >> 10 & 31) << 3);
            return real_.quad(*style, marked);
        }
        if (!owner || v[0].exact.z == 0)
            return count == 4 ? real_.quad(*style, v) : real_.triangle(*style, v);
        const int view = ((owner & 0xFF) - 1) & 1, car = std::min(owner >> 8, MOST_CARS);
        Moved &way = ways[view][car][style->sky];
        if (shown && !known[view][car][style->sky])
            way = redraw_move(tape.scene, *shown, owner, style->sky), known[view][car][style->sky] = true;
        const SceneView &from = tape.scene.view[view];
        redraw_polygon(real_, *style, v, count, way, from.x + (float)style->to_x, from.y + (float)style->to_y);
    };
    while (p < end) {
        const Kind kind = *(const Kind *)next(4);
        switch (kind) {
        case STYLE:
            style = (const GpuStyle *)next(sizeof(GpuStyle));
            seen = first || meets(tape.display, style->clip_x0, style->clip_y0, style->clip_x1 + 1, style->clip_y1 + 1);
            break;
        case TRIANGLE: { const GpuVertex *v = ((const Triangle *)next(sizeof(Triangle)))->v; if (seen) polygon(v, 3); break; }
        case QUAD: { const GpuVertex *v = ((const Quad *)next(sizeof(Quad)))->v; if (seen) polygon(v, 4); break; }
        case RECT: {
            const Rect &r = *(const Rect *)next(sizeof(Rect));
            if (seen)
                real_.rect(*style, r.corner, r.w, r.h);
            break;
        }
        case LINE: { const Line &l = *(const Line *)next(sizeof(Line)); if (seen) real_.line(*style, l.a, l.b); break; }
        case FILL: {
            const Fill &f = *(const Fill *)next(sizeof(Fill));
            if (first || meets(tape.display, f.area.x, f.area.y, f.area.x + f.area.w, f.area.y + f.area.h))
                real_.fill(f.area.x, f.area.y, f.area.w, f.area.h, clear_ < 0 ? (uint16_t)f.colour : (uint16_t)clear_);
            break;
        }
        case UPLOAD: {
            const Area &a = *(const Area *)next(sizeof(Area));
            const uint16_t *pixels = (const uint16_t *)next((size_t)a.w * a.h * 2);
            if (first)
                real_.upload(a.x, a.y, a.w, a.h, pixels);
            break;
        }
        case COPY: { const Copy &c = *(const Copy *)next(sizeof(Copy)); if (first) real_.copy(c.from_x, c.from_y, c.to.x, c.to.y, c.to.w, c.to.h); break; }
        case READ: {
            Read r;                         // a pointer may want 8 bytes
            memcpy(&r, next(sizeof r), sizeof r);
            if (first)
                real_.read(r.area.x, r.area.y, r.area.w, r.area.h, r.pixels);
            break;
        }
        case SQUEEZE: { const Squeeze &s = *(const Squeeze *)next(sizeof(Squeeze)); real_.squeeze(s.width, s.still); break; }
        case RACE: next(sizeof(uint32_t)); if (first) real_.race(); break;
        case PRESENT: real_.present(*(const GpuDisplay *)next(sizeof(GpuDisplay))); break;
        }
    }
}

void GpuQueue::triangle(const GpuStyle &s, const GpuVertex v[3])
{
    if (!taped())
        return real_.triangle(s, v);
    style(s);
    put(TRIANGLE, *(const Triangle *)v);
}

void GpuQueue::quad(const GpuStyle &s, const GpuVertex v[4])
{
    if (!taped())
        return real_.quad(s, v);
    style(s);
    put(QUAD, *(const Quad *)v);
}

void GpuQueue::rect(const GpuStyle &s, const GpuVertex &corner, int w, int h)
{
    if (!taped())
        return real_.rect(s, corner, w, h);
    style(s);
    put(RECT, Rect{corner, w, h});
}

void GpuQueue::line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b)
{
    if (!taped())
        return real_.line(s, a, b);
    style(s);
    put(LINE, Line{a, b});
}

void GpuQueue::fill(int x, int y, int w, int h, uint16_t colour)
{
    if (!taped())
        return real_.fill(x, y, w, h, colour);
    put(FILL, Fill{{x, y, w, h}, colour});
}

void GpuQueue::upload(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!taped())
        return real_.upload(x, y, w, h, pixels);
    if (mine_->size > MOST)
        hand(nullptr);
    put(UPLOAD, Area{x, y, w, h});
    const size_t bytes = (size_t)w * h * 2;
    memcpy(mine_->more(whole(bytes)), pixels, bytes);
}

void GpuQueue::copy(int from_x, int from_y, int x, int y, int w, int h)
{
    if (!taped())
        return real_.copy(from_x, from_y, x, y, w, h);
    put(COPY, Copy{from_x, from_y, {x, y, w, h}});
}

void GpuQueue::read(int x, int y, int w, int h, uint16_t *pixels)
{
    if (!taped())
        return real_.read(x, y, w, h, pixels);
    put(READ, Read{{x, y, w, h}, pixels});
    hand(nullptr);
    finish();
    go_on();
}

void GpuQueue::squeeze(float width, float still)
{
    if (!taped())
        return real_.squeeze(width, still);
    put(SQUEEZE, Squeeze{width, still});
}

void GpuQueue::race()
{
    if (!taped())
        return real_.race();
    put(RACE, uint32_t(0));
}

void GpuQueue::present(const GpuDisplay &d)
{
    if (!taped())
        return real_.present(d);
    put(PRESENT, d);
    mine_->display = d;
}

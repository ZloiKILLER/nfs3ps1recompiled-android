#include "gpu_queue.h"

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
    finish();
    if (!able)
        thread_.join();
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
    running_ = false;
}

void GpuQueue::finish()
{
    std::unique_lock<std::mutex> lock(lock_);
    turn_.wait(lock, [this] { return !busy_; });
}

void GpuQueue::hand(const Picture *p)
{
    const auto from = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(lock_);
        turn_.wait(lock, [this] { return !busy_; });
        std::swap(mine_, theirs_);
        theirs_->shows = p;
        if (p) {
            theirs_->picture = *p;
            theirs_->picture.game_ms = ms_since(from);
        }
        busy_ = true;
    }
    turn_.notify_all();
    mine_->size = 0;
    styled_ = false;
}

void GpuQueue::picture(const Picture &p)
{
    if (running_)
        hand(&p);
}

void GpuQueue::work()
{
    double idle = 0, drawn = 0;             // since the last picture
    for (;;) {
        auto from = std::chrono::steady_clock::now();
        {
            std::unique_lock<std::mutex> lock(lock_);
            turn_.wait(lock, [this] { return busy_ || leave_; });
            if (!busy_)
                break;
        }
        idle += ms_since(from);
        from = std::chrono::steady_clock::now();
        repeat(*theirs_);
        drawn += ms_since(from);
        if (theirs_->shows) {
            Picture p = theirs_->picture;
            p.idle_ms = idle, p.drawn_ms = drawn;
            idle = drawn = 0;
            calls_.show(p);
        }
        {
            std::lock_guard<std::mutex> lock(lock_);
            busy_ = false;
        }
        turn_.notify_all();
    }
    calls_.end();
}

void GpuQueue::repeat(const Tape &tape)
{
    const GpuStyle *style = nullptr;
    const uint8_t *p = tape.at, *const end = tape.at + tape.size;
    const auto next = [&p](size_t bytes) { const uint8_t *was = p; p += whole(bytes); return was; };
    while (p < end) {
        const Kind kind = *(const Kind *)next(4);
        switch (kind) {
        case STYLE: style = (const GpuStyle *)next(sizeof(GpuStyle)); break;
        case TRIANGLE: real_.triangle(*style, ((const Triangle *)next(sizeof(Triangle)))->v); break;
        case QUAD: real_.quad(*style, ((const Quad *)next(sizeof(Quad)))->v); break;
        case RECT: { const Rect &r = *(const Rect *)next(sizeof(Rect)); real_.rect(*style, r.corner, r.w, r.h); break; }
        case LINE: { const Line &l = *(const Line *)next(sizeof(Line)); real_.line(*style, l.a, l.b); break; }
        case FILL: { const Fill &f = *(const Fill *)next(sizeof(Fill)); real_.fill(f.area.x, f.area.y, f.area.w, f.area.h, (uint16_t)f.colour); break; }
        case UPLOAD: {
            const Area &a = *(const Area *)next(sizeof(Area));
            real_.upload(a.x, a.y, a.w, a.h, (const uint16_t *)next((size_t)a.w * a.h * 2));
            break;
        }
        case COPY: { const Copy &c = *(const Copy *)next(sizeof(Copy)); real_.copy(c.from_x, c.from_y, c.to.x, c.to.y, c.to.w, c.to.h); break; }
        case READ: {
            Read r;                         // a pointer may want 8 bytes
            memcpy(&r, next(sizeof r), sizeof r);
            real_.read(r.area.x, r.area.y, r.area.w, r.area.h, r.pixels);
            break;
        }
        case SQUEEZE: { const Squeeze &s = *(const Squeeze *)next(sizeof(Squeeze)); real_.squeeze(s.width, s.still); break; }
        case RACE: next(sizeof(uint32_t)), real_.race(); break;
        case PRESENT: real_.present(*(const GpuDisplay *)next(sizeof(GpuDisplay))); break;
        }
    }
}

void GpuQueue::triangle(const GpuStyle &s, const GpuVertex v[3])
{
    if (!running_)
        return real_.triangle(s, v);
    style(s);
    put(TRIANGLE, *(const Triangle *)v);
}

void GpuQueue::quad(const GpuStyle &s, const GpuVertex v[4])
{
    if (!running_)
        return real_.quad(s, v);
    style(s);
    put(QUAD, *(const Quad *)v);
}

void GpuQueue::rect(const GpuStyle &s, const GpuVertex &corner, int w, int h)
{
    if (!running_)
        return real_.rect(s, corner, w, h);
    style(s);
    put(RECT, Rect{corner, w, h});
}

void GpuQueue::line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b)
{
    if (!running_)
        return real_.line(s, a, b);
    style(s);
    put(LINE, Line{a, b});
}

void GpuQueue::fill(int x, int y, int w, int h, uint16_t colour)
{
    if (!running_)
        return real_.fill(x, y, w, h, colour);
    put(FILL, Fill{{x, y, w, h}, colour});
}

void GpuQueue::upload(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!running_)
        return real_.upload(x, y, w, h, pixels);
    if (mine_->size > MOST)
        hand(nullptr);
    put(UPLOAD, Area{x, y, w, h});
    const size_t bytes = (size_t)w * h * 2;
    memcpy(mine_->more(whole(bytes)), pixels, bytes);
}

void GpuQueue::copy(int from_x, int from_y, int x, int y, int w, int h)
{
    if (!running_)
        return real_.copy(from_x, from_y, x, y, w, h);
    put(COPY, Copy{from_x, from_y, {x, y, w, h}});
}

void GpuQueue::read(int x, int y, int w, int h, uint16_t *pixels)
{
    if (!running_)
        return real_.read(x, y, w, h, pixels);
    put(READ, Read{{x, y, w, h}, pixels});
    hand(nullptr);
    finish();
}

void GpuQueue::squeeze(float width, float still)
{
    if (!running_)
        return real_.squeeze(width, still);
    put(SQUEEZE, Squeeze{width, still});
}

void GpuQueue::race()
{
    if (!running_)
        return real_.race();
    put(RACE, uint32_t(0));
}

void GpuQueue::present(const GpuDisplay &d)
{
    if (!running_)
        return real_.present(d);
    put(PRESENT, d);
}

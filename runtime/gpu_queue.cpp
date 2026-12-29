#include "gpu_queue.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <system_error>
#include <type_traits>

namespace {
constexpr size_t MOST = 4 << 20;            // a tape this long is handed over before its picture is complete: menus that load a lot
// Of so many pictures that are shown again one is made both ways and compared. It takes several times as long as the others, so once so many of a race have
// agreed it is only every fourth of these. For the debug mode one is made anew in ten times as many, to know what the memory is good for.
constexpr unsigned ROUND = 29, PROVED = 100;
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
// How long this thread has been on a core so far
double thread_ms()
{
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec t = {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1000 + (double)t.tv_nsec / 1e6;
#else
    return 0;
#endif
}
// Draws nothing: what is left is the reading of a tape and the moving of its points.
struct Nothing : GpuBackend {
    void triangle(const GpuStyle &, const GpuVertex *) override {}
    void quad(const GpuStyle &, const GpuVertex *) override {}
    void rect(const GpuStyle &, const GpuVertex &, int, int) override {}
    void line(const GpuStyle &, const GpuVertex &, const GpuVertex &) override {}
    void fill(int, int, int, int, uint16_t) override {}
    void upload(int, int, int, int, const uint16_t *) override {}
    void copy(int, int, int, int, int, int) override {}
    void read(int, int, int, int, uint16_t *) override {}
    void present(const GpuDisplay &) override {}
    bool quick() const override { return able; }
    int again(const GpuHow *, const GpuCorners *, const GpuPlan *, int, int to) override { return to; }
    bool able = false;
};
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
    mine_->whole |= s.whole;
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
    kept_ = nullptr, of_ = nullptr;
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
    if (measures && p) {
        const double now = thread_ms();
        mine_->picture.played_ms = now - played_, played_ = now;
    }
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
    mine_->size = 0, mine_->whole = false;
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
    if (!first) {
        const unsigned turn = ++again_ % ROUND, round = again_ / ROUND;
        p.way = mistaken_ || (measures && turn == ROUND / 2 && round % 10 == 0) ? Picture::ANEW
            : turn == 0 && (round <= PROVED || round % 4 == 0) ? Picture::CHECKED : Picture::REMEMBERED;
    } else if (kept_->scene.anew) {
        again_ = 0;
    }
    real_.memory = GpuMemory();
    const auto from = std::chrono::steady_clock::now();
    const double worked = measures ? thread_ms() : 0;
    repeat(*kept_, first, &shown_, p.way);
    p.worked_ms = measures ? thread_ms() - worked : 0;
    p.memory = real_.memory, p.polygons = polygons_;
    mistaken_ = mistaken_ || p.memory.wrong;
    p.idle_ms = idle_, p.drawn_ms = drawn_ + ms_since(from);
    idle_ = drawn_ = 0;
    if (calls_.show)
        calls_.show(p);
    if (p.way == Picture::CHECKED && measures && (of_ == kept_ || kept_->whole) && again_ / ROUND % 8 == 0) {
        Nothing nothing;
        const auto start = std::chrono::steady_clock::now();
        nothing.able = real_.quick();
        to_ = &nothing;
        repeat(*kept_, false, &shown_, Picture::REMEMBERED);
        to_ = &real_;
        moving_ms = ms_since(start);
    }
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

void GpuQueue::hand_over(std::unique_lock<std::mutex> &lock)
{
    if (!calls_.hand_over)
        return;
    lock.unlock();
    calls_.hand_over();
    lock.lock();
}

void GpuQueue::work()
{
    std::unique_lock<std::mutex> lock(lock_);
    for (;;) {
        auto from = std::chrono::steady_clock::now();
        const auto something = [this] { return waiting_ || leave_ || (kept_ && !rests_ && !settling_); };
        if (!something())
            hand_over(lock);
        turn_.wait(lock, something);
        if (!waiting_ && leave_)
            break;
        if (waiting_ && !waiting_->picture.kept) {
            Tape *tape = waiting_;
            waiting_ = second_, second_ = nullptr;
            busy_ = other_ = true;
            hand_over(lock);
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
            if (!next_picture(time, lock))
                hand_over(lock);
    }
    lock.unlock();
    calls_.end();
}

namespace {
bool meets(const GpuDisplay &d, int x0, int y0, int x1, int y1) { return x0 < d.x + d.w && x1 > d.x && y0 < d.y + d.h && y1 > d.y; }
}

void GpuQueue::shorten(const Tape &tape)
{
    herd_.clear(), steps_.clear();
    const GpuStyle *style = nullptr;
    bool seen = true, polygons = false;
    const uint8_t *p = tape.at, *const end = tape.at + tape.size;
    const auto next = [&p](size_t bytes) { const uint8_t *was = p; p += whole(bytes); return was; };
    const auto polygon = [&](const GpuVertex *v, int count) {
        const int n = herd_.size(), view = ((v[0].exact.owner & 0xFF) - 1) & 1;
        const SceneView &from = tape.scene.view[view];
        herd_.add(*style, v, count, from.x + (float)style->to_x, from.y + (float)style->to_y, seen, !polygons);
        if (!polygons)
            steps_.push_back({n, n, herd_.runs().size() - 1, 0, nullptr, nullptr});
        steps_.back().to = n + 1, steps_.back().runs_to = herd_.runs().size();
        polygons = true;
    };
    while (p < end) {
        const uint8_t *const call = p;
        const Kind kind = *(const Kind *)next(4);
        bool wanted = false;
        switch (kind) {
        case STYLE:
            style = (const GpuStyle *)next(sizeof(GpuStyle));
            seen = meets(tape.display, style->clip_x0, style->clip_y0, style->clip_x1 + 1, style->clip_y1 + 1);
            break;
        case TRIANGLE: polygon(((const Triangle *)next(sizeof(Triangle)))->v, 3); break;
        case QUAD: polygon(((const Quad *)next(sizeof(Quad)))->v, 4); break;
        case RECT: next(sizeof(Rect)), wanted = seen; break;
        case LINE: next(sizeof(Line)), wanted = seen; break;
        case FILL: next(sizeof(Fill)), wanted = true; break;
        case UPLOAD: { const Area &a = *(const Area *)next(sizeof(Area)); next((size_t)a.w * a.h * 2); break; }
        case COPY: next(sizeof(Copy)); break;
        case READ: next(sizeof(Read)); break;
        case SQUEEZE: next(sizeof(Squeeze)), wanted = true; break;
        case RACE: next(sizeof(uint32_t)); break;
        case PRESENT: next(sizeof(GpuDisplay)), wanted = true; break;
        }
        if (wanted)
            steps_.push_back({0, 0, 0, 0, call, style}), polygons = false;
    }
    short_of_ = shows_;
}

// shown: where the cameras and the cars are to be, for a picture that is kept. All that is not first is only the drawing into the picture itself.
void GpuQueue::repeat(const Tape &tape, bool first, const Between::Shown *shown, Picture::Way way)
{
    GpuBackend &real = *to_;
    // The first time all is found out, and remembered for the next. Not of polygons that are drawn from whole pixels: with each pixel that a corner moves
    // the texture lies otherwise on them, so every other one would have new corners, and a draw would be parted at each of those.
    const bool anew = first || of_ != &tape, keeps = tape.picture.kept && !tape.whole && !mistaken_ && (anew || way != Picture::ANEW);
    if (anew)
        of_ = keeps ? &tape : nullptr;
    real.memory.check = way == Picture::CHECKED;
    shows_ += anew;
    real.memory.show = keeps ? shows_ * 2 + 1 : 0;     // never 0, however long it goes on
    real.memory.first = anew;
    size_t number = 0;
    unsigned calls = 0;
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
    const auto polygon = [&](const GpuVertex *v, int count, size_t n) {
        real.memory.place = nullptr, real.memory.plan = nullptr;
        if (keeps) {
            if (n >= memos_.size())
                memos_.resize(n + 1024), plans_.resize(n + 1024);
            real.memory.place = &memos_[n], real.memory.plan = &plans_[n];
            plans_[n].parts = 0;
            if (anew)
                memos_[n].there = false;
        }
        const uint16_t owner = v[0].exact.owner;
        if (clear_ >= 0 && !owner && count == 4 && !style->textured && !style->semi && (v[3].x - v[0].x) * (v[3].y - v[0].y) > tape.display.w * tape.display.h / 3) {
            GpuVertex marked[4] = {v[0], v[1], v[2], v[3]};
            for (GpuVertex &m : marked)
                m.r = (uint8_t)(clear_ << 3), m.g = (uint8_t)((clear_ >> 5 & 31) << 3), m.b = (uint8_t)((clear_ >> 10 & 31) << 3);
            return real.quad(*style, marked);
        }
        if (!owner || v[0].exact.z == 0)
            return count == 4 ? real.quad(*style, v) : real.triangle(*style, v);
        const int view = ((owner & 0xFF) - 1) & 1, car = std::min(owner >> 8, MOST_CARS);
        Moved &way = ways[view][car][style->sky];
        if (shown && !known[view][car][style->sky])
            way = redraw_move(tape.scene, *shown, owner, style->sky), known[view][car][style->sky] = true;
        const SceneView &from = tape.scene.view[view];
        redraw_polygon(real, *style, v, count, way, from.x + (float)style->to_x, from.y + (float)style->to_y);
    };
    const auto meanwhile = [this] {
        if (calls_.meanwhile && to_ == &real_)
            calls_.meanwhile();
    };
    const auto one_call = [&] {
        const Kind kind = *(const Kind *)next(4);
        if (kind == PRESENT || (++calls & 63) == 0)
            meanwhile();
        switch (kind) {
        case STYLE:
            style = (const GpuStyle *)next(sizeof(GpuStyle));
            seen = first || meets(tape.display, style->clip_x0, style->clip_y0, style->clip_x1 + 1, style->clip_y1 + 1);
            break;
        case TRIANGLE: { const GpuVertex *v = ((const Triangle *)next(sizeof(Triangle)))->v; if (seen) polygon(v, 3, number); number++; real.memory.place = nullptr; break; }
        case QUAD: { const GpuVertex *v = ((const Quad *)next(sizeof(Quad)))->v; if (seen) polygon(v, 4, number); number++; real.memory.place = nullptr; break; }
        case RECT: {
            const Rect &r = *(const Rect *)next(sizeof(Rect));
            if (seen)
                real.rect(*style, r.corner, r.w, r.h);
            break;
        }
        case LINE: { const Line &l = *(const Line *)next(sizeof(Line)); if (seen) real.line(*style, l.a, l.b); break; }
        case FILL: {
            const Fill &f = *(const Fill *)next(sizeof(Fill));
            if (first || meets(tape.display, f.area.x, f.area.y, f.area.x + f.area.w, f.area.y + f.area.h))
                real.fill(f.area.x, f.area.y, f.area.w, f.area.h, clear_ < 0 ? (uint16_t)f.colour : (uint16_t)clear_);
            break;
        }
        case UPLOAD: {
            const Area &a = *(const Area *)next(sizeof(Area));
            const uint16_t *pixels = (const uint16_t *)next((size_t)a.w * a.h * 2);
            if (first)
                real.upload(a.x, a.y, a.w, a.h, pixels);
            break;
        }
        case COPY: { const Copy &c = *(const Copy *)next(sizeof(Copy)); if (first) real.copy(c.from_x, c.from_y, c.to.x, c.to.y, c.to.w, c.to.h); break; }
        case READ: {
            Read r;                         // a pointer may want 8 bytes
            memcpy(&r, next(sizeof r), sizeof r);
            if (first)
                real.read(r.area.x, r.area.y, r.area.w, r.area.h, r.pixels);
            break;
        }
        case SQUEEZE: { const Squeeze &s = *(const Squeeze *)next(sizeof(Squeeze)); real.squeeze(s.width, s.still); break; }
        case RACE: next(sizeof(uint32_t)); if (first) real.race(); break;
        case PRESENT: real.present(*(const GpuDisplay *)next(sizeof(GpuDisplay))); break;
        }
    };
    if (!keeps || anew || clear_ >= 0 || !real.quick()) {
        while (p < end)
            one_call();
        real.memory.check = false;
        polygons_ = (int)number;
        return;
    }
    // Shown again: the polygons all at once as far as that goes, the others as at the first time.
    if (short_of_ != shows_)
        shorten(tape);
    constexpr int CHUNK = 128;
    GpuHow how[CHUNK];
    GpuCorners at[CHUNK];
    if ((size_t)herd_.size() > plans_.size())
        memos_.resize((size_t)herd_.size()), plans_.resize((size_t)herd_.size());
    const auto by_hand = [&](int n) {
        const Herd::One &one = herd_.one(n);
        style = one.style;
        polygon(one.v, one.count, (size_t)n);
        real.memory.place = nullptr, real.memory.plan = nullptr;
    };
    // By hand, and what comes out is held against what move() says and what again() would have done
    const auto compare = [&](int n, GpuHow is, const GpuCorners &corners) {
        if (!herd_.one(n).seen)
            return;                         // it is not for the picture shown, and never drawn again
        GpuMemory &memory = real.memory;
        const GpuPlan was = plans_[(size_t)n];
        memory.asked = memory.drew = 0, memory.expect = is == HOW_SHOWN ? &corners : nullptr;
        by_hand(n);
        memory.expect = nullptr;
        const GpuPlan &now = plans_[(size_t)n];
        if (is == HOW_HIDDEN && memory.drew)
            real.mistaken("it is to be seen");
        if (is == HOW_SHOWN && !memory.asked)
            real.mistaken("it is not to be seen");
        if (was.whole() && now.whole() && was.era == now.era && (was.parts != now.parts || memcmp(was.first, now.first, 4u * now.parts) ||
                                                                 memcmp(was.state, now.state, 2u * now.parts) || memcmp(was.count, now.count, now.parts)))
            real.mistaken("the way it is drawn");
    };
    for (const Step &s : steps_) {
        if (s.call) {
            p = s.call, style = s.style, seen = true;
            one_call();
            continue;
        }
        for (size_t k = s.runs_from; k < s.runs_to; k++) {
            const Herd::Run &run = herd_.runs()[k];
            const int view = ((run.owner & 0xFF) - 1) & 1, car = std::min(run.owner >> 8, MOST_CARS);
            Moved &way = ways[view][car][run.sky];
            if (run.owner && !known[view][car][run.sky])
                way = redraw_move(tape.scene, *shown, run.owner, run.sky), known[view][car][run.sky] = true;
            for (int from = run.from; from < run.to; from += CHUNK) {
                const int many = std::min(CHUNK, run.to - from);
                meanwhile();
                herd_.move(run, way, from, from + many, how, at);
                for (int i = 0; i < many; i++) {
                    if (real.memory.check) {
                        compare(from + i, how[i], at[i]);
                        continue;
                    }
                    i = real.again(how, at, &plans_[(size_t)from], i, many);
                    if (i >= many)
                        break;
                    real.memory.by_hand++, real.memory.cut += how[i] == HOW_BY_HAND, real.memory.through += how[i] == HOW_SHOWN && herd_.one(from + i).style->semi;
                    by_hand(from + i);
                }
            }
        }
    }
    real.memory.check = false;
    polygons_ = herd_.size();
}

void GpuQueue::triangle(const GpuStyle &s, const GpuVertex v[3])
{
    if (!taped())
        return v[0].exact.spare & FACE_AWAY ? void() : real_.triangle(s, v);
    style(s);
    put(TRIANGLE, *(const Triangle *)v);
}

void GpuQueue::quad(const GpuStyle &s, const GpuVertex v[4])
{
    if (!taped())
        return v[0].exact.spare & FACE_AWAY ? void() : real_.quad(s, v);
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

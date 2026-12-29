// Drawing on a second core. Stands between gpu.cpp and the backend that draws: what the game's thread wants drawn is written down, a picture at
// a time, and a thread of its own repeats it to the backend, in the same order. Nothing is left out. While it is not running all goes straight
// through, on the caller's thread.
// A picture of a race can be kept: the thread then shows it again and again, moved to the moment of each refresh (redraw.h), until the next one's
// time has come. What was loaded for it is only loaded once.
#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu.h"
#include "redraw.h"

class GpuQueue : public GpuBackend {
public:
    // What the game knows of a picture and showing it needs
    struct Picture {
        double moment = 0;          // port_moment()
        bool racing = false;        // port_racing()
        double game_ms = 0;         // how long the game waited until the thread could take it
        double idle_ms = 0;         // how long the thread waited for something to do before that
        double drawn_ms = 0;        // how long it was at work on what it was given
        bool kept = false;          // it is one of those that are shown several times
        bool first = true;          // and this is the first time
        double behind = 0;          // steps from the game to what is shown
        enum Way { ANEW, REMEMBERED, CHECKED } way = ANEW;      // how its polygons were made, see GpuMemory
        GpuMemory memory;           // of this one: how many
        int polygons = 0;
        double played_ms = 0;       // for the log, if `measures`: how long the game's thread has been on a core for it
        double worked_ms = 0;       // and this thread for the drawing, of one that is kept
    };
    // Called on the thread: at its beginning (false: it cannot draw, and ends), when a picture is drawn, and at its end; and before each time
    // that a kept one is drawn: waits until the screen has room for another, and gives the time that it will be seen at, and the time now, both as
    // Scene::time has them.
    struct When { double seen, now; };
    struct Calls {
        std::function<bool()> begin;
        std::function<void(const Picture &)> show;
        std::function<void()> end;
        std::function<When()> next;
        // For a show() that puts off a kept picture till the chip can take it, or nullptr. meanwhile: now and then while the next one is drawn;
        // hand_over: it has to be done now, as there is nothing to draw next, or something that is not kept.
        std::function<void()> meanwhile, hand_over;
    };

    explicit GpuQueue(GpuBackend &real) : real_(real) {}
    ~GpuQueue() override;

    // The rest is for the game's thread. After start() the backend is the other thread's until stop() comes back, when all is drawn.
    bool start(Calls calls);
    void stop();
    bool running() const { return running_; }
    bool measures = false;                  // before start(): for the debug mode
    double moving_ms = 0;                   // for show(): how long the reading of a tape and the moving of its points took by themselves, now and then
    void finish();                          // waits until all that was asked for so far is drawn; then a kept one rests until go_on() or the next tape
    void go_on();
    // While it is running: hands over all since the last one; it ends with a present(). Waits until the last one is drawn and shown.
    void picture(const Picture &p);
    // The same for a picture that is to be kept. note(): as soon as it is known where its cameras and cars are; the picture may take longer. One that
    // was handed over in pieces, or while the thread was not running, cannot be: it is drawn, and the next one is shown.
    void note(const Scene &s);
    void keep(const Picture &p, const Scene &s);
    // For the checks on the PC, in place of start(): no thread, but all is written down as with one, and refresh() does what the thread does for a
    // refresh of the screen at that time. False: no picture is kept. at: what was shown.
    void alone(bool on);
    bool refresh(double time);
    const Between::Shown &shown() const { return shown_; }
    const Between &between() const { return between_; }
    // Also for them: the kept picture moved to where the next one is, and that one itself. seen: after each. clear: the colour that the pictures begin
    // with in place of the game's, to see where nothing is drawn; -1: that. False: there are no such two yet.
    bool compare(const std::function<void(const GpuDisplay &d, const Scene &s, bool moved)> &seen, int clear = -1);

    bool glows() const override { return real_.glows(); }
    void triangle(const GpuStyle &s, const GpuVertex v[3]) override;
    void quad(const GpuStyle &s, const GpuVertex v[4]) override;
    void rect(const GpuStyle &s, const GpuVertex &corner, int w, int h) override;
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override;
    void fill(int x, int y, int w, int h, uint16_t colour) override;
    void upload(int x, int y, int w, int h, const uint16_t *pixels) override;
    void copy(int from_x, int from_y, int x, int y, int w, int h) override;
    void read(int x, int y, int w, int h, uint16_t *pixels) override;       // waits for its answer
    void squeeze(float width, float still) override;
    void race() override;
    void present(const GpuDisplay &d) override;

private:
    enum Kind : uint32_t { STYLE, TRIANGLE, QUAD, RECT, LINE, FILL, UPLOAD, COPY, READ, SQUEEZE, RACE, PRESENT };
    // Calls one after another, each its kind and what it was given, in steps of 4 bytes
    struct Tape {
        uint8_t *at = nullptr;
        size_t size = 0, room = 0;
        bool shows = false;                 // it ends with a picture
        bool whole = false;                 // some of it is GpuStyle::whole
        Picture picture;
        Scene scene;                        // of one that is kept
        GpuDisplay display = {};            // where the last picture in it is
        ~Tape();
        uint8_t *more(size_t bytes);
    };
    template <typename T> void put(Kind kind, const T &what);
    void style(const GpuStyle &s);
    void hand(const Picture *p);
    void settle(std::unique_lock<std::mutex> &lock);
    bool taped() const { return running_ || alone_; }
    void work();
    void hand_over(std::unique_lock<std::mutex> &lock);
    bool next_picture(When time, std::unique_lock<std::mutex> &lock);
    void take();
    void repeat(const Tape &tape, bool first = true, const Between::Shown *shown = nullptr, Picture::Way way = Picture::ANEW);

    GpuBackend &real_;
    GpuBackend *to_ = &real_;               // whom repeat() draws to
    double played_ = 0;                     // the game's thread's
    Calls calls_;
    std::thread thread_;
    bool running_ = false, alone_ = false;
    Tape tapes_[4];
    Tape *mine_ = &tapes_[0];
    GpuStyle last_;                         // the style that my tape ends with
    bool styled_ = false;                   // it has one
    bool parted_ = false;                   // the beginning of its picture has been handed over

    std::mutex lock_;                       // for what follows
    std::condition_variable turn_;
    Tape *waiting_ = nullptr;               // handed over, and not taken yet
    Tape *second_ = nullptr;                // and the one after it: only of those that are kept, so that the game can go on
    Tape *kept_ = nullptr;                  // the picture that is shown again and again
    bool busy_ = false;                     // the thread is drawing
    bool other_ = false;                    // and it is not one that is kept
    int wanted_ = 0;                        // so many wait for it to take what is waiting_
    int settling_ = 0;                      // and so many for it to have nothing to do: nothing is drawn again till then
    bool rests_ = false;                    // see finish()
    bool leave_ = false;
    Between between_;
    Between::Shown shown_;                  // the drawing side's own
    int clear_ = -1;
    // What a tape has, in short, for showing it again: polygons one after another, or one of the other things that are to be done each time
    struct Step { int from, to; size_t runs_from, runs_to; const uint8_t *call; const GpuStyle *style; };
    void shorten(const Tape &tape);
    std::vector<GpuMemo> memos_;            // the drawing side's, too: of the polygons of the tape that it showed last
    std::vector<GpuPlan> plans_;
    Herd herd_;                             // the same polygons
    std::vector<Step> steps_;
    uint32_t short_of_ = 0;                 // that tape, as in shows_
    const Tape *of_ = nullptr;              // that tape
    uint32_t shows_ = 0;                    // so many were shown for the first time
    int polygons_ = 0;
    unsigned again_ = 0;                    // so many pictures of this race were shown again
    bool mistaken_ = false;                 // something was not as it was remembered: from then on nothing is
    double idle_ = 0, drawn_ = 0;           // since the last picture
};

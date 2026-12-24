// Drawing on a second core. Stands between gpu.cpp and the backend that draws: what the game's thread wants drawn is written down, a picture at
// a time, and a thread of its own repeats it to the backend, in the same order. Nothing is left out. While it is not running all goes straight
// through, on the caller's thread.
#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "gpu.h"

class GpuQueue : public GpuBackend {
public:
    // What the game knows of a picture and showing it needs
    struct Picture {
        unsigned half = 0;          // port_halves()
        bool racing = false;        // port_racing()
        double game_ms = 0;         // how long the game waited until the thread could take it
        double idle_ms = 0;         // how long the thread waited for something to do before that
        double drawn_ms = 0;        // how long it was at work on what it was given
    };
    // Called on the thread: at its beginning (false: it cannot draw, and ends), when a picture is drawn, and at its end.
    struct Calls {
        std::function<bool()> begin;
        std::function<void(const Picture &)> show;
        std::function<void()> end;
    };

    explicit GpuQueue(GpuBackend &real) : real_(real) {}
    ~GpuQueue() override;

    // The rest is for the game's thread. After start() the backend is the other thread's until stop() comes back, when all is drawn.
    bool start(Calls calls);
    void stop();
    bool running() const { return running_; }
    void finish();                          // waits until all that was asked for so far is drawn
    // While it is running: hands over all since the last one; it ends with a present(). Waits until the last one is drawn and shown.
    void picture(const Picture &p);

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
        Picture picture;
        ~Tape();
        uint8_t *more(size_t bytes);
    };
    template <typename T> void put(Kind kind, const T &what);
    void style(const GpuStyle &s);
    void hand(const Picture *p);
    void work();
    void repeat(const Tape &tape);

    GpuBackend &real_;
    Calls calls_;
    std::thread thread_;
    bool running_ = false;
    Tape tapes_[2];
    Tape *mine_ = &tapes_[0], *theirs_ = &tapes_[1];
    GpuStyle last_;                         // the style that my tape ends with
    bool styled_ = false;                   // it has one

    std::mutex lock_;                       // for what follows
    std::condition_variable turn_;
    bool busy_ = false;                     // the thread has a tape, theirs_; else both are the game's
    bool leave_ = false;
};

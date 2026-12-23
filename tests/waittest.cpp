// A loop that only looks at memory has to end when an event changes it: another thread says that something is due, psx_poll() then
// writes the word the loop waits for. Built with the port's optimisation, which is what could spoil it.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "psx.h"

std::atomic<int> g_due;
void psx_poll(Ctx &) { SW(0x80100000, 1), g_due = 0; }
u32 psx_io_read(u32, int) { return 0; }
void psx_io_write(u32, u32, int) {}
void psx_bios(Ctx &, u32) {}
void psx_syscall(Ctx &, u32) {}
void psx_break(Ctx &, u32) { abort(); }
u32 psx_mfc0(Ctx &, int) { return 0; }
void psx_mtc0(Ctx &, int, u32) {}
void psx_rfe(Ctx &) {}
void psx_fatal(const Ctx *, const char *, ...) { abort(); }

int main()
{
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        g_due = 1;
        std::this_thread::sleep_for(std::chrono::seconds(5));
        puts("the loop does not end");
        fflush(stdout);
        _Exit(1);
    }).detach();
    static Ctx c;
    psx_call(c, 0x80050000);
    printf("ended with %u\n", c.r[2]);
    fflush(stdout);
    _Exit(0);
}

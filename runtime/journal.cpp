#include "journal.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#include <csignal>
#include <dlfcn.h>
#include <fcntl.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace {

constexpr size_t ROOM = 32768;
char g_kept[ROOM];              // whole lines
size_t g_length = 0;
char g_path[1024];
bool g_debug = false;
FILE *g_file = nullptr;
std::mutex g_lock;

void open_file()
{
    g_file = fopen(g_path, "w");
    if (!g_file)
        return;
    fwrite(g_kept, 1, g_length, g_file);
    fflush(g_file);
}

void put(const char *line)
{
    if (g_file) {
        fprintf(g_file, "%s\n", line);
        fflush(g_file);         // the last line before a crash is the one that matters
        return;
    }
    const size_t length = strlen(line) + 1;
    if (length > ROOM / 2)
        return;
    if (g_length + length > ROOM) {             // the older half goes
        const char *from = (const char *)memchr(g_kept + ROOM / 2, '\n', g_length - ROOM / 2);
        const size_t gone = from ? (size_t)(from + 1 - g_kept) : g_length;
        memmove(g_kept, g_kept + gone, g_length -= gone);
    }
    memcpy(g_kept + g_length, line, length - 1);
    g_kept[g_length + length - 1] = '\n';
    g_length += length;
}

#ifdef __ANDROID__
constexpr int SIGNALS[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
struct sigaction g_before[sizeof SIGNALS / sizeof *SIGNALS];

// Which library a place in the code is in and where in it, as addr2line wants it.
int describe(char *to, size_t room, const char *what, uintptr_t place)
{
    Dl_info at;
    if (!dladdr((void *)place, &at) || !at.dli_fname)
        return snprintf(to, room, "%s %lx\n", what, (unsigned long)place);
    const char *slash = strrchr(at.dli_fname, '/');
    return snprintf(to, room, "%s %lx of %.100s (%.60s)\n", what, (unsigned long)(place - (uintptr_t)at.dli_fbase), slash ? slash + 1 : at.dli_fname,
                    at.dli_sname ? at.dli_sname : "?");
}

// No locks and no memory here: the crash may have come in the middle of either.
void crashed(int signal, siginfo_t *info, void *context)
{
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++)
        sigaction(SIGNALS[i], &g_before[i], nullptr);
    const mcontext_t &at = ((const ucontext_t *)context)->uc_mcontext;
#ifdef __aarch64__
    const uintptr_t place = at.pc, from = at.regs[30];
#elif defined(__arm__)
    const uintptr_t place = at.arm_pc, from = at.arm_lr;
#else
    const uintptr_t place = 0, from = 0;
    (void)at;
#endif
    char line[256];
    int length = snprintf(line, sizeof line, "crashed: signal %d at %p\n", signal, info->si_addr);
    const int file = open(g_path, O_WRONLY | O_CREAT | (g_file ? O_APPEND : O_TRUNC), 0600);
    if (file >= 0) {
        if (!g_file)
            (void)!write(file, g_kept, g_length);
        (void)!write(file, line, (size_t)length);
        // the linker is asked last: if the crash was in it, the rest is written already
        length = describe(line, sizeof line, "in", place);
        (void)!write(file, line, (size_t)length);
        length = describe(line, sizeof line, "called from", from);
        (void)!write(file, line, (size_t)length);
        close(file);
    }
    // Android writes its own report. For abort() and for a fault alike it is enough to go on: both come again.
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++)
        if (SIGNALS[i] == signal && (g_before[i].sa_flags & SA_SIGINFO) && g_before[i].sa_sigaction)
            g_before[i].sa_sigaction(signal, info, context);
}

void watch()
{
    struct sigaction action = {};
    action.sa_sigaction = crashed;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++)
        sigaction(SIGNALS[i], &action, &g_before[i]);
}
#endif

}  // namespace

void journal_open(const char *path, bool debug)
{
    {
        std::lock_guard<std::mutex> lock(g_lock);
        snprintf(g_path, sizeof g_path, "%s", path);
        g_debug = debug;
        char when[64];
        const time_t now = time(nullptr);
        strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&now));
        put(when);
        if (debug)
            open_file();
    }
#ifdef __ANDROID__
    watch();
#endif
}

void journal_line(const char *line)
{
    std::lock_guard<std::mutex> lock(g_lock);
#ifdef __ANDROID__
    if (g_debug)
        __android_log_write(ANDROID_LOG_INFO, "nfs3ps1", line);
#endif
    put(line);
}

void journal_keep()
{
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_file)
        open_file();
}

bool journal_debug() { return g_debug; }

// runtime/journal.cpp: journal_run FILE DEBUG LINES END. Writes that many lines; END is "quiet", "keep" (something went wrong, and one line more)
// or, on a phone, "crash" or "abort".
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../runtime/journal.h"

int main(int argc, char **argv)
{
    if (argc != 5)
        return 2;
    journal_open(argv[1], atoi(argv[2]) != 0);
    for (int i = 0; i < atoi(argv[3]); i++) {
        char line[64];
        snprintf(line, sizeof line, "line %d", i);
        journal_line(line);
    }
    if (!strcmp(argv[4], "keep")) {
        journal_keep();
        journal_line("after");
    }
    if (!strcmp(argv[4], "crash"))
        *(volatile int *)8 = 1;
    if (!strcmp(argv[4], "abort"))
        abort();
}

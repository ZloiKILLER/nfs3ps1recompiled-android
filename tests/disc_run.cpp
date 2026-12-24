// Drives runtime/disc.cpp from tests/test_disc_cpp.py.
//   disc_run IMAGE info                 the number of sectors
//   disc_run IMAGE edition              which edition: 0 the right one, 1 changed, 2 another, 3 damaged; serial; what is said; whether the sound of the movies is there
//   disc_run IMAGE files PATH...        for each: lba, size and CRC-32 of the whole file, or "none"
//   disc_run IMAGE list LISTFILE        the same for every line of LISTFILE
//   disc_run IMAGE raw OUTFILE LBA...   the sectors one after another into OUTFILE; "read LBA" or "fail LBA" for each
//   disc_run IMAGE ahead SEED           sectors in the orders a game has, with a thread that reads ahead and without: how many, how many differ
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "disc.h"

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall WideCharToMultiByte(unsigned, unsigned long, const wchar_t *, int, char *, int, const char *, int *);
#endif

static uint32_t crc32(const std::string &s) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
            table[i] = c;
        }
    uint32_t c = ~0u;
    for (char ch : s) c = c >> 8 ^ table[(uint8_t)(c ^ (uint8_t)ch)];
    return ~c;
}

static void one_file(Disc *d, const std::string &path) {
    uint32_t lba, size;
    std::string data;
    if (!disc_find(d, path.c_str(), lba, size)) {
        printf("none\n");
        return;
    }
    if (!disc_read_file(d, path.c_str(), data)) {
        printf("unreadable\n");
        return;
    }
    printf("%u %u %08x %u\n", lba, size, crc32(data), (unsigned)data.size());
}

static int run(const std::vector<std::string> &args) {
    if (args.size() < 2) return 1;
    std::string error;
    Disc *d = disc_open(args[0].c_str(), error);
    if (!d) {
        printf("error: %s\n", error.c_str());
        return 2;
    }
    const std::string &what = args[1];
    if (what == "info") {
        printf("%u\n", disc_sectors(d));
    } else if (what == "edition") {
        std::string serial, why;
        const int edition = (int)disc_edition(d, serial, why);
        printf("%d|%s|%s|%d\n", edition, serial.c_str(), why.c_str(), disc_whole(d));
    } else if (what == "files") {
        for (size_t i = 2; i < args.size(); i++) one_file(d, args[i]);
    } else if (what == "list" && args.size() > 2) {
        FILE *f = fopen(args[2].c_str(), "r");
        if (!f) return 1;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            one_file(d, line);
        }
        fclose(f);
    } else if (what == "ahead" && args.size() > 2) {
        Disc *plain = disc_open(args[0].c_str(), error);
        std::vector<uint32_t> order;
        srand((unsigned)strtoul(args[2].c_str(), nullptr, 10));
        const uint32_t count = disc_sectors(d);
        const auto any = [&](uint32_t n) { return ((uint32_t)rand() << 15 ^ (uint32_t)rand()) % n; };
        for (int k = 0; k < 30; k++) {
            const uint32_t from = any(count + 8), length = 1 + any(120), rounds = 1 + any(3);
            for (uint32_t i = 0; i < length * rounds; i++) order.push_back(from + i % length);      // some of them past the end
        }
        int differ = 0, waits = 0;
        disc_ahead(d);
        for (uint32_t lba : order) {
            uint8_t one[2352] = {}, other[2352] = {};
            if (lba % 3)                    // as in a race; the others at once
                while (!disc_ready(d, lba)) waits++, std::this_thread::yield();
            const bool a = disc_read_raw(d, lba, one), b = disc_read_raw(plain, lba, other);
            differ += a != b || (a && memcmp(one, other, sizeof one));
        }
        std::string x, y;                   // a whole file while the thread is at work
        disc_ready(d, count / 2);
        if (disc_read_file(d, "SYSTEM.CNF", x) != disc_read_file(plain, "SYSTEM.CNF", y) || x != y) differ++;
        disc_close(plain);
        printf("%u %d\n", (unsigned)order.size(), differ);
    } else if (what == "raw" && args.size() > 2) {
        FILE *f = fopen(args[2].c_str(), "wb");
        if (!f) return 1;
        for (size_t i = 3; i < args.size(); i++) {
            uint32_t lba = (uint32_t)strtoul(args[i].c_str(), nullptr, 10);
            uint8_t sector[2352];
            if (disc_read_raw(d, lba, sector)) {
                fwrite(sector, 1, sizeof sector, f);
                printf("read %u\n", lba);
            } else {
                printf("fail %u\n", lba);
            }
        }
        fclose(f);
    } else {
        return 1;
    }
    disc_close(d);
    return 0;
}

#ifdef _WIN32
// the image's path may not fit the local code page
int wmain(int argc, wchar_t **argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) {
        int n = WideCharToMultiByte(65001, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n, 0);
        WideCharToMultiByte(65001, 0, argv[i], -1, &s[0], n, nullptr, nullptr);
        s.resize(n - 1);
        args.push_back(s);
    }
    return run(args);
}
#else
int main(int argc, char **argv) { return run(std::vector<std::string>(argv + 1, argv + argc)); }
#endif

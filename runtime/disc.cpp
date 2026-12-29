// The disc image. A CHD goes through libchdr a hunk at a time; anything else is a row of bytes (Flat: a plain file, or one unpacked in places)
// in which the sectors are looked for by what is in them. Above that all are just sectors by LBA. What the formats are like: TECHNICAL.md.md.
// The ISO 9660 directory tree is read once at open: it is small, and a damaged or cut off image is then refused before the game starts.
#include "disc.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <libchdr/chd.h>
#include <miniz.h>

#include "texts.h"

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned, unsigned long, const char *, int, wchar_t *, int);
#endif

namespace {

const int RAW = 2352;                   // a sector as it is on the disc
const int FRAME = 2352 + 96;            // a sector in a CD CHD: subcode follows it
const uint32_t MOST = 1000000;          // sectors: more than any disc has
const int CACHED = 16;                  // hunks kept: a stream and the game's files are read by turns
const uint8_t SYNC[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};

const char *broken() { return words(Text::image_broken); }
const char *not_ps1() { return words(Text::image_not_ps1); }

// A run of sectors stored in the CHD. Sectors between runs (pregaps chdman did not store) are silence.
struct Track {
    uint32_t lba, frame, count;         // first sector on the disc, first frame in the CHD, length
    bool audio;
    int stored;                         // bytes of a sector that are there: 2352, 2336 (from the subheader on) or 2048 (only the data)
};

struct Hunk {
    uint32_t number;
    uint64_t used;
    std::vector<uint8_t> data;
};

struct Entry {
    uint32_t lba, size;
};

FILE *open_utf8(const char *path) {
#ifdef _WIN32
    // fopen takes the local code page, the path is UTF-8
    const unsigned utf8 = 65001;
    int n = MultiByteToWideChar(utf8, 0, path, -1, nullptr, 0);
    if (n <= 0) {
        errno = ENOENT;
        return nullptr;
    }
    std::vector<wchar_t> wide(n);
    MultiByteToWideChar(utf8, 0, path, -1, wide.data(), n);
    return _wfopen(wide.data(), L"rb");
#else
    return fopen(path, "rb");
#endif
}

bool seek(FILE *f, int64_t at, int whence) {
#ifdef _WIN32
    return _fseeki64(f, at, whence) == 0;
#else
    return fseeko(f, (off_t)at, whence) == 0;
#endif
}

int64_t tell(FILE *f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return ftello(f);
#endif
}

uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int from_bcd(uint8_t v) { return (v >> 4) > 9 || (v & 15) > 9 ? -1 : (v >> 4) * 10 + (v & 15); }

uint8_t bcd(uint32_t v) { return (uint8_t)(v / 10 * 16 + v % 10); }

// Sync, header and, where there is only data, the subheader, before what is stored of a sector
void dress(uint8_t out[RAW], uint32_t lba, int stored) {
    const uint32_t a = lba + 150;
    memcpy(out, SYNC, 12);
    out[12] = bcd(a / (60 * 75)), out[13] = bcd(a / 75 % 60), out[14] = bcd(a % 75), out[15] = 2;
    if (stored == 2048) {
        const uint8_t data[8] = {0, 0, 8, 0, 0, 0, 8, 0};
        memcpy(out + 16, data, 8);
        memset(out + 24 + 2048, 0, RAW - 24 - 2048);
    }
}

// The bytes of an image that is not a CHD
struct Flat {
    FILE *file;
    int64_t size = 0;
    explicit Flat(FILE *f) : file(f) {}
    virtual ~Flat() {}
    virtual bool read(int64_t at, size_t count, uint8_t *out) {
        return at >= 0 && at <= size && (int64_t)count <= size - at && direct(at, count, out);
    }
    bool direct(int64_t at, size_t count, void *out) { return seek(file, at, SEEK_SET) && fread(out, 1, count, file) == count; }
};

// A PBP, as PSP and Vita take PS1 games: blocks of 16 whole sectors, each packed by itself.
struct Pbp : Flat {
    static const int BLOCK = 16 * RAW, INDEX = 0x4000, DATA = 0x100000;
    struct Block { int64_t at; uint32_t size; };
    std::vector<Block> blocks;
    std::vector<uint8_t> packed, open = std::vector<uint8_t>(BLOCK);
    int64_t opened = -1;
    using Flat::Flat;

    // nullptr, or what is wrong with it
    const char *start(int64_t whole) {
        uint8_t head[0x28], magic[16], id[4];
        if (!direct(0, sizeof head, head)) return broken();
        const int64_t disc = le32(head + 0x24);
        if (!direct(disc, sizeof magic, magic)) return broken();
        if (!memcmp(magic, "PSTITLEIMG", 10)) return words(Text::image_discs);
        if (memcmp(magic, "PSISOIMG0000", 12)) return words(Text::image_pbp);
        if (!direct(disc + 0x400, 4, id)) return broken();
        if (id[0] != '_') return words(Text::image_locked);
        std::vector<uint8_t> index(DATA - INDEX);
        if (!direct(disc + INDEX, index.size(), index.data())) return broken();
        for (size_t p = 0; p + 32 <= index.size(); p += 32) {
            const Block b = {disc + DATA + le32(&index[p]), (uint32_t)(index[p + 4] | index[p + 5] << 8)};
            if (!b.size) break;
            if (b.size > BLOCK || b.at + b.size > whole) return broken();
            blocks.push_back(b);
        }
        size = (int64_t)blocks.size() * BLOCK;
        return blocks.empty() ? broken() : nullptr;
    }
    bool read(int64_t at, size_t count, uint8_t *out) override {
        if (at < 0 || at > size || (int64_t)count > size - at) return false;
        while (count) {
            const int64_t number = at / BLOCK;
            const size_t from = (size_t)(at % BLOCK), part = std::min(count, BLOCK - from);
            if (number != opened) {
                const Block &b = blocks[(size_t)number];
                opened = -1;
                if (b.size == BLOCK) {
                    if (!direct(b.at, BLOCK, open.data())) return false;
                } else {
                    packed.resize(b.size);
                    if (!direct(b.at, b.size, packed.data())) return false;
                    const size_t got = tinfl_decompress_mem_to_mem(open.data(), BLOCK, packed.data(), b.size, 0);
                    if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || (got < BLOCK && number + 1 < (int64_t)blocks.size())) return false;
                    memset(&open[got], 0, BLOCK - got);     // the last one may be short
                }
                opened = number;
            }
            memcpy(out, &open[from], part);
            at += part, out += part, count -= part;
        }
        return true;
    }
};

// An ECM: the image without what can be computed. The places of its runs are put down once; what was left out for the drive's sake (EDC, ECC)
// stays zero, as in a CHD.
struct Ecm : Flat {
    struct Run { int64_t out, at; uint32_t count; uint8_t type; };
    std::vector<Run> runs;
    size_t last = 0;
    using Flat::Flat;
    static int stored(int type) { return type == 0 ? 1 : type == 1 ? 3 + 0x800 : type == 2 ? 4 + 0x800 : 4 + 0x914; }
    static int full(int type) { return type == 0 ? 1 : type == 1 ? RAW : RAW - 16; }

    bool start(int64_t whole) {
        std::vector<uint8_t> window(1 << 16);
        int64_t base = -1, at = 4;
        size_t held = 0;
        auto byte = [&]() -> int {
            if (base < 0 || at < base || at >= base + (int64_t)held) {
                if (at >= whole) return -1;
                base = at;
                held = (size_t)std::min<int64_t>(window.size(), whole - at);
                if (!direct(at, held, window.data())) return -1;
            }
            return window[(size_t)(at++ - base)];
        };
        for (;;) {
            int b = byte();
            if (b < 0) return false;
            const int type = b & 3;
            uint64_t count = b >> 2 & 31;
            for (int bits = 5; b & 0x80; bits += 7) {
                if ((b = byte()) < 0 || bits > 31) return false;
                count |= (uint64_t)(b & 0x7F) << bits;
            }
            if ((uint32_t)count == 0xFFFFFFFF) return size > 0;
            const uint32_t n = (uint32_t)count + 1;
            runs.push_back({size, at, n, (uint8_t)type});
            at += (int64_t)n * stored(type), size += (int64_t)n * full(type);
            if (at > whole || size > (int64_t)MOST * FRAME || runs.size() > 1u << 20) return false;
        }
    }
    bool read(int64_t at, size_t count, uint8_t *out) override {
        if (at < 0 || at > size || (int64_t)count > size - at) return false;
        while (count) {
            auto has = [&](size_t i) { return i < runs.size() && runs[i].out <= at && at < runs[i].out + (int64_t)runs[i].count * full(runs[i].type); };
            if (!has(last) && !has(++last))
                last = std::upper_bound(runs.begin(), runs.end(), at, [](int64_t v, const Run &x) { return v < x.out; }) - runs.begin() - 1;
            const Run &x = runs[last];
            size_t part;
            if (!x.type) {
                part = (size_t)std::min<int64_t>(count, x.out + x.count - at);
                if (!direct(x.at + (at - x.out), part, out)) return false;
            } else {
                const int64_t number = (at - x.out) / full(x.type);
                const size_t from = (size_t)((at - x.out) % full(x.type));
                uint8_t in[4 + 0x914], one[RAW] = {};
                if (!direct(x.at + number * stored(x.type), stored(x.type), in)) return false;
                if (x.type == 1) {
                    memcpy(one, SYNC, 12), memcpy(one + 12, in, 3), one[15] = 1;
                    memcpy(one + 16, in + 3, 0x800);
                } else {
                    memcpy(one, in, 4), memcpy(one + 4, in, stored(x.type));
                }
                part = std::min(count, full(x.type) - from);
                memcpy(out, one + from, part);
            }
            at += part, out += part, count -= part;
        }
        return true;
    }
};

// Names are compared without the ";1" and without case.
std::string key(const char *name, size_t length) {
    std::string s;
    for (size_t i = 0; i < length && name[i] != ';'; i++) {
        char c = name[i];
        s += c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c == '\\' ? '/' : c;
    }
    // a name without an extension may be written as "NAME."
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

}  // namespace

// Sectors read beforehand. The disc goes by pieces of some sectors each. The game asks for one after another or, for the music, goes round among
// some dozens of them, so as many are kept.
struct Ahead {
    static const uint32_t FURTHER = 4;              // pieces behind the last one asked for
    static const size_t MEMORY = 3 << 19;
    struct Piece { uint32_t number, good; uint64_t used; std::vector<uint8_t> data; };     // good: sectors, up to the first that cannot be read

    Disc &disc;
    const uint32_t size, last;                      // of a piece, in sectors; the number of the last piece
    std::mutex source;                              // the image itself; taken before `lock` where both are
    std::mutex lock;                                // all that follows
    std::condition_variable wake;
    std::vector<Piece> kept;
    uint32_t wanted = UINT32_MAX;
    uint64_t clock = 0;
    bool stop = false;
    std::thread thread;

    Ahead(Disc &d, uint32_t sectors_a_piece);
    ~Ahead();
    Piece *find(uint32_t number);
    void get(uint32_t number);                      // with `source` held
    void work();
    bool ready(uint32_t lba);
    bool read(uint32_t lba, uint8_t out[RAW]);
};

struct Disc {
    FILE *file = nullptr;
    chd_file *chd = nullptr;
    std::unique_ptr<Flat> flat;         // if it is no CHD
    int64_t first = 0;                  // where in it sector 0 is,
    int stride = RAW, stored = RAW;     // how far apart the sectors are and how much of each is there
    uint32_t sectors = 0;
    int unit = FRAME;                   // of a CHD: bytes from sector to sector
    uint32_t per_hunk = 0;
    std::vector<Track> tracks;
    std::vector<Hunk> cache;
    uint64_t clock = 0;
    std::map<std::string, Entry> files;
    uint64_t folders = 0;               // the bytes of all of them
    std::unique_ptr<Ahead> ahead;

    ~Disc() {
        ahead.reset();                  // it reads from the rest
        if (chd) chd_close(chd);        // leaves the FILE to us
        if (file) fclose(file);
    }

    const uint8_t *frame(uint32_t n) {
        uint32_t number = n / per_hunk;
        Hunk *oldest = nullptr;
        for (Hunk &h : cache) {
            if (h.number == number) {
                h.used = ++clock;
                return h.data.data() + (size_t)(n % per_hunk) * unit;
            }
            if (!oldest || h.used < oldest->used) oldest = &h;
        }
        if (cache.size() < CACHED) {
            cache.push_back({UINT32_MAX, 0, std::vector<uint8_t>((size_t)per_hunk * unit)});
            oldest = &cache.back();
        }
        oldest->number = UINT32_MAX;    // a failed read leaves rubbish behind
        if (chd_read(chd, number, oldest->data.data()) != CHDERR_NONE) return nullptr;
        oldest->number = number;
        oldest->used = ++clock;
        return oldest->data.data() + (size_t)(n % per_hunk) * unit;
    }

    bool raw(uint32_t lba, uint8_t out[RAW]) {
        if (lba >= sectors) return false;
        if (!chd) {
            if (stored != RAW) dress(out, lba, stored);
            return flat->read(first + (int64_t)lba * stride, stored, out + (stored == RAW ? 0 : stored == 2048 ? 24 : 16));
        }
        for (const Track &t : tracks) {
            if (lba < t.lba || lba - t.lba >= t.count) continue;
            const uint8_t *p = frame(t.frame + (lba - t.lba));
            if (!p) return false;
            if (t.stored != RAW) {
                dress(out, lba, t.stored);
                memcpy(out + (t.stored == 2048 ? 24 : 16), p, t.stored);
                return true;
            }
            memcpy(out, p, RAW);
            if (t.audio) {
                // CHD keeps audio samples big-endian
                for (int i = 0; i < RAW; i += 2) {
                    uint8_t x = out[i];
                    out[i] = out[i + 1];
                    out[i + 1] = x;
                }
                return true;
            }
            static const uint8_t zero[12] = {};
            if (!memcmp(out, zero, 12)) memcpy(out, SYNC, 12);
            if (!memcmp(out + 12, zero, 4)) {
                uint32_t a = lba + 150;
                out[12] = bcd(a / (60 * 75));
                out[13] = bcd(a / 75 % 60);
                out[14] = bcd(a % 75);
                out[15] = 2;
            }
            return true;
        }
        memset(out, 0, RAW);
        return true;
    }

    // The 2048-byte data of `size` bytes' worth of sectors.
    bool extent(uint32_t lba, uint32_t size, std::string &out) {
        uint32_t count = size / 2048 + (size % 2048 != 0);
        out.clear();
        // no file that is read whole is that long: the size in a damaged or a made-up image may be anything
        if (size > 64u << 20 || lba > sectors || count > sectors - lba) return false;
        out.resize(size);
        uint8_t sector[RAW];
        for (uint32_t i = 0; i < count; i++) {
            if (!raw(lba + i, sector)) {
                out.clear();
                return false;
            }
            uint32_t left = size - i * 2048;
            memcpy(&out[(size_t)i * 2048], sector + 24, left < 2048 ? left : 2048);
        }
        return true;
    }

    bool walk(uint32_t lba, uint32_t size, const std::string &prefix, int depth) {
        std::string dir;
        // ISO 9660 allows eight levels; more, or more than 2 MB of directories (many may be one and the same), is a broken or looping tree
        if (depth > 8 || (folders += size) > 2u << 20 || !extent(lba, size, dir)) return false;
        const uint8_t *d = (const uint8_t *)dir.data();
        for (size_t p = 0; p < dir.size();) {
            size_t n = d[p];
            if (!n) {                   // records do not cross sectors: the rest of this one is empty
                p = (p / 2048 + 1) * 2048;
                continue;
            }
            if (n < 34 || p + n > dir.size() || 33u + d[p + 32] > n) return false;
            const char *name = (const char *)d + p + 33;
            size_t length = d[p + 32];
            if (!(length == 1 && (uint8_t)name[0] <= 1)) {      // not "." or ".."
                uint32_t at = le32(d + p + 2), bytes = le32(d + p + 10);
                std::string path = prefix + key(name, length);
                if (d[p + 25] & 2) {
                    if (!walk(at, bytes, path + "/", depth + 1)) return false;
                } else {
                    if (at > sectors || bytes / 2048 + (bytes % 2048 != 0) > sectors - at) return false;
                    files[path] = {at, bytes};
                }
            }
            p += n;
        }
        return true;
    }

    // The CD tracks of a CHD, from its CHT2 (or older CHTR) metadata.
    bool read_tracks(std::string &error) {
        const chd_header *h = chd_get_header(chd);
        if ((h->unitbytes != FRAME && h->unitbytes != 2048) || !h->hunkbytes || h->hunkbytes > 1u << 20 || h->hunkbytes % h->unitbytes) {
            error = not_ps1();
            return false;
        }
        unit = (int)h->unitbytes;
        per_hunk = h->hunkbytes / unit;
        if (unit == 2048) {             // chdman's "createdvd", made of an ISO
            stored = 2048;
            sectors = (uint32_t)std::min<uint64_t>(h->logicalbytes / unit, MOST);
            tracks.push_back({0, 0, sectors, false, 2048});
            return true;
        }
        uint64_t frames = h->logicalbytes / FRAME;
        uint32_t lba = 0, at = 0;
        for (uint32_t i = 0; i < 99; i++) {
            char text[256] = {};
            uint32_t length = 0, tag = 0;
            uint8_t flags = 0;
            int number = 0, count = 0, pregap = 0, postgap = 0;
            char type[32] = {}, sub[32] = {}, pgtype[32] = {}, pgsub[32] = {};
            if (chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, i, text, sizeof text - 1, &length, &tag, &flags) == CHDERR_NONE) {
                if (sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
                           &number, type, sub, &count, &pregap, pgtype, pgsub, &postgap) != 8) {
                    error = broken();
                    return false;
                }
            } else if (chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, i, text, sizeof text - 1, &length, &tag, &flags) == CHDERR_NONE) {
                if (sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &number, type, sub, &count) != 4) {
                    error = broken();
                    return false;
                }
            } else {
                break;
            }
            const int here = !strcmp(type, "MODE2") || !strcmp(type, "MODE2_FORM_MIX") ? RAW - 16 : !strcmp(type, "MODE1") || !strcmp(type, "MODE2_FORM1") ? 2048 : RAW;
            if (i == 0 && here == RAW && strcmp(type, "MODE2_RAW")) {
                error = words(Text::image_not_ps1);
                return false;
            }
            if (i == 0) stored = here;
            // a pregap marked "V..." is stored as part of the track's frames, any other exists only on the disc
            bool stored = pgtype[0] == 'V';
            if (count <= 0 || pregap < 0 || postgap < 0 || pregap > 1000000 || postgap > 1000000 || (stored && pregap >= count)
                || (uint64_t)at + (uint32_t)count > frames) {
                error = broken();
                return false;
            }
            Track t = {lba, at, (uint32_t)count, !strcmp(type, "AUDIO"), here};
            if (i == 0) {
                // LBA 0 is the start of the first track's data: its pregap is before the addresses begin
                if (stored) t.frame += pregap, t.count -= pregap;
            } else if (!stored) {
                t.lba += pregap;
            }
            tracks.push_back(t);
            lba = t.lba + t.count + postgap;
            if (lba > MOST) {
                error = broken();
                return false;
            }
            at += ((uint32_t)count + 3) / 4 * 4;   // every track starts on a multiple of 4 frames
        }
        if (tracks.empty()) {
            error = words(Text::image_not_cd);
            return false;
        }
        sectors = lba;
        return true;
    }

    // What is known, but not an image that can be played from
    static const char *unknown(const char *magic, size_t got) {
        if (got < 8) return not_ps1();
        if (!memcmp(magic, "PK\3\4", 4) || !memcmp(magic, "7z\xBC\xAF", 4) || !memcmp(magic, "Rar!", 4))
            return words(Text::image_archive);
        if (!memcmp(magic, "CISO", 4) || !memcmp(magic, "ZISO", 4))
            return words(Text::image_cso);
        if (!memcmp(magic, "FILE ", 5) || !memcmp(magic, "[CloneCD", 8) || !memcmp(magic, "MEDIA DE", 8))
            return words(Text::image_sheet);
        return nullptr;
    }

    // Whole sectors begin with a sync and say their own address, wherever in the file they are: an image may have the disc's first two seconds
    // in front (NRG), subcode between the sectors (CCD, MDF), or something behind them. Sectors without the sync have to be looked for by the
    // volume's description in sector 16.
    const char *find_sectors() {
        std::vector<uint8_t> head((size_t)std::min<int64_t>(flat->size, 1 << 20));
        if (!flat->read(0, head.size(), head.data())) return broken();
        const uint8_t *begin = head.data(), *end = begin + head.size();
        for (const uint8_t *p = begin; (p = std::search(p, end, SYNC, SYNC + 12)) != end; p++) {
            if (end - p < 16) break;
            const int minute = from_bcd(p[12]), second = from_bcd(p[13]), part = from_bcd(p[14]);
            const int64_t at = p - begin;
            int step = 0;
            for (int s : {RAW, FRAME, RAW + 16})
                if (!step && end - p >= s + 12 && !memcmp(p + s, SYNC, 12)) step = s;
            if (!step && at == 0) step = RAW;           // there is only this one: cut short
            if (!step || minute < 0 || second < 0 || part < 0) continue;
            if (p[15] != 2) return not_ps1();
            stride = step;
            first = at - ((int64_t)(minute * 60 + second) * 75 + part - 150) * step;
            if (first < 0) first = at;                  // addresses of another disc: the image begins here
            return size_up();
        }
        static const uint8_t VOLUME[6] = {1, 'C', 'D', '0', '0', '1'};
        for (int s : {2048, RAW - 16})
            for (int gap : {0, 150}) {
                const int64_t at = (int64_t)(gap + 16) * s + (s == 2048 ? 0 : 8);
                if (at + 6 > (int64_t)head.size() || memcmp(begin + at, VOLUME, 6)) continue;
                stride = stored = s;
                first = (int64_t)gap * s;
                return size_up();
            }
        return not_ps1();
    }
    const char *size_up() {
        const int64_t count = (flat->size - first) / stride;
        if (count <= 16 || count > MOST) return broken();
        sectors = (uint32_t)count;
        return nullptr;
    }

    bool open(const char *path, std::string &error) {
        file = open_utf8(path);
        if (!file) {
            error = errno == ENOENT ? words(Text::image_missing) : words(Text::image_closed);
            return false;
        }
        char magic[8] = {};
        size_t got = fread(magic, 1, sizeof magic, file);
        if (ferror(file)) {
            error = words(Text::image_unread);
            return false;
        }
        if (got == 8 && !memcmp(magic, "MComprHD", 8)) {
            seek(file, 0, SEEK_SET);
            chd_error e = chd_open_file(file, CHD_OPEN_READ, nullptr, &chd);
            if (e != CHDERR_NONE) {
                chd = nullptr;
                error = e == CHDERR_REQUIRES_PARENT ? words(Text::image_parent)
                      : e == CHDERR_UNSUPPORTED_VERSION || e == CHDERR_UNSUPPORTED_FORMAT ? words(Text::image_chd)
                      : broken();
                return false;
            }
            if (!read_tracks(error)) return false;
        } else {
            const int64_t size = seek(file, 0, SEEK_END) ? tell(file) : -1;
            const char *wrong = size < 0 ? broken() : unknown(magic, got);
            if (!wrong && got == 8 && !memcmp(magic, "\0PBP", 4)) {
                Pbp *pbp = new Pbp(file);
                flat.reset(pbp);
                wrong = pbp->start(size);
            } else if (!wrong && got == 8 && !memcmp(magic, "ECM", 4)) {
                Ecm *ecm = new Ecm(file);
                flat.reset(ecm);
                if (!ecm->start(size)) wrong = broken();
            } else {
                flat.reset(new Flat(file));
                flat->size = size;
            }
            if (!wrong) wrong = find_sectors();
            if (wrong) {
                error = wrong;
                return false;
            }
        }

        uint8_t pvd[RAW];
        if (sectors <= 16) {
            error = not_ps1();
            return false;
        }
        if (!raw(16, pvd)) {
            error = broken();
            return false;
        }
        const uint8_t *v = pvd + 24;
        if (v[0] != 1 || memcmp(v + 1, "CD001", 5) || memcmp(v + 8, "PLAYSTATION", 11)) {
            error = not_ps1();
            return false;
        }
        if (!walk(le32(v + 158), le32(v + 166), "", 1)) {
            error = broken();
            return false;
        }
        return true;
    }
};

Ahead::Ahead(Disc &d, uint32_t sectors_a_piece) : disc(d), size(sectors_a_piece), last((d.sectors - 1) / sectors_a_piece) {
    kept.resize(std::max<size_t>(MEMORY / (size * RAW), 4 * FURTHER), {UINT32_MAX, 0, 0, {}});
    thread = std::thread(&Ahead::work, this);
}

Ahead::~Ahead() {
    {
        std::lock_guard<std::mutex> hold(lock);
        stop = true;
    }
    wake.notify_all();
    thread.join();
}

Ahead::Piece *Ahead::find(uint32_t number) {
    for (Piece &p : kept)
        if (p.number == number) return &p;
    return nullptr;
}

void Ahead::get(uint32_t number) {
    std::vector<uint8_t> data;
    {
        std::lock_guard<std::mutex> hold(lock);
        if (find(number)) return;
        Piece *oldest = &kept[0];
        for (Piece &p : kept)
            if (p.used < oldest->used) oldest = &p;
        oldest->number = UINT32_MAX;
        data.swap(oldest->data);
    }
    data.resize((size_t)size * RAW);
    uint32_t good = 0;
    while (good < size && disc.raw(number * size + good, &data[(size_t)good * RAW])) good++;
    std::lock_guard<std::mutex> hold(lock);
    Piece *to = find(UINT32_MAX);                   // the one emptied above: nobody else fills any without `source`
    to->number = number, to->good = good, to->used = ++clock;
    to->data.swap(data);
}

void Ahead::work() {
    for (;;) {
        uint32_t next = UINT32_MAX;
        {
            std::unique_lock<std::mutex> hold(lock);
            wake.wait(hold, [&] {
                if (stop) return true;
                for (uint32_t i = 0; wanted != UINT32_MAX && i <= FURTHER && wanted + i <= last; i++)
                    if (!find(wanted + i)) {
                        next = wanted + i;
                        return true;
                    }
                return false;
            });
            if (stop) return;
        }
        std::lock_guard<std::mutex> hold(source);
        get(next);
    }
}

bool Ahead::ready(uint32_t lba) {
    bool there, news;
    {
        std::lock_guard<std::mutex> hold(lock);
        news = wanted != lba / size;
        wanted = lba / size;
        there = wanted > last || find(wanted);
    }
    if (news) wake.notify_one();
    return there;
}

bool Ahead::read(uint32_t lba, uint8_t out[RAW]) {
    if (lba >= disc.sectors) return false;
    const auto have = [&] {
        std::lock_guard<std::mutex> hold(lock);
        Piece *p = find(lba / size);
        if (!p || lba % size >= p->good) return false;
        p->used = ++clock;
        memcpy(out, &p->data[(size_t)(lba % size) * RAW], RAW);
        return true;
    };
    ready(lba);
    if (have()) return true;
    std::lock_guard<std::mutex> hold(source);
    get(lba / size);
    return have() || disc.raw(lba, out);            // behind one that cannot be read
}

Disc *disc_open(const char *path, std::string &error) {
    Disc *d = new Disc;
    error.clear();
    if (d->open(path, error)) return d;
    delete d;
    return nullptr;
}

void disc_close(Disc *d) { delete d; }

uint32_t disc_sectors(const Disc *d) { return d->sectors; }

bool disc_whole(const Disc *d) { return d->stored != 2048; }

bool disc_read_raw(Disc *d, uint32_t lba, uint8_t out[2352]) { return d->ahead ? d->ahead->read(lba, out) : d->raw(lba, out); }

void disc_ahead(Disc *d) {
    if (!d->ahead) d->ahead.reset(new Ahead(*d, d->chd ? std::max(1u, d->per_hunk) : 8));
}

bool disc_ready(Disc *d, uint32_t lba) { return !d->ahead || d->ahead->ready(lba); }

bool disc_find(Disc *d, const char *path, uint32_t &lba, uint32_t &size) {
    while (*path == '/' || *path == '\\') path++;
    // the version may only end the last part of the path, where key() stops
    auto it = d->files.find(key(path, strlen(path)));
    if (it == d->files.end()) return false;
    lba = it->second.lba;
    size = it->second.size;
    return true;
}

bool disc_read_file(Disc *d, const char *path, std::string &out) {
    uint32_t lba, size;
    out.clear();
    std::unique_lock<std::mutex> hold;
    if (d->ahead) hold = std::unique_lock<std::mutex>(d->ahead->source);
    return disc_find(d, path, lba, size) && d->extent(lba, size, out);
}

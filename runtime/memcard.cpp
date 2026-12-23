#include "memcard.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "port.h"

// A card is 16 blocks of 8 KB, a block 64 frames of 128 bytes. In block 0 are, frame by frame: "MC", then for each of the other 15 blocks its
// state, the size of the file, the number of the file's next block counted from 0, and the name; a list of broken frames; a copy of the first
// one. The last byte of each is all others by exclusive or.
namespace {
constexpr uint32_t CARD = 128 * 1024, FRAME = 128, BLOCK = 8192, FRAMES = CARD / FRAME, BLOCKS = 16;
constexpr uint32_t FIRST = 0x51, MIDDLE = 0x52, LAST = 0x53, FREE = 0xA0;

struct Card {
    bool there = false;
    std::string path;
    std::vector<uint8_t> data;
} g_cards[2];
struct Open { bool used; int slot; std::vector<uint32_t> blocks; uint32_t at; } g_open[8];

uint32_t get(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
void put(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}
uint8_t *entry(Card &c, uint32_t block) { return &c.data[block * FRAME]; }
void seal(uint8_t *frame)
{
    frame[FRAME - 1] = 0;
    for (uint32_t i = 0; i < FRAME - 1; i++)
        frame[FRAME - 1] ^= frame[i];
}
void set_entry(Card &c, uint32_t block, uint32_t state, uint32_t size, uint32_t next, const std::string &name)
{
    uint8_t *e = entry(c, block);
    memset(e, 0, FRAME);
    put(e, state), put(e + 4, size);
    e[8] = (uint8_t)next, e[9] = (uint8_t)(next >> 8);
    memcpy(e + 10, name.data(), name.size() < 20 ? name.size() : 20);
    seal(e);
}
std::vector<uint8_t> blank()
{
    Card c;
    c.data.assign(CARD, 0);
    uint8_t *first = &c.data[0];
    first[0] = 'M', first[1] = 'C';
    seal(first);
    for (uint32_t i = 1; i < BLOCKS; i++)
        set_entry(c, i, FREE, 0, 0xFFFF, "");
    for (uint32_t i = 16; i < 36; i++)
        memset(&c.data[i * FRAME], 0xFF, 4), memset(&c.data[i * FRAME + 8], 0xFF, 2);
    memcpy(&c.data[63 * FRAME], first, FRAME);
    return c.data;
}

// All of it, first beside the old one: whatever happens, one whole card is left
bool save(Card &c)
{
    const std::string beside = c.path + ".new";
    FILE *f = fopen(beside.c_str(), "wb");
    bool good = f && fwrite(c.data.data(), 1, CARD, f) == CARD && !fflush(f);
#ifndef _WIN32
    good = good && !fsync(fileno(f));       // or a phone that loses its power may keep the name without what is in it
#endif
    good = f && !fclose(f) && good;
#ifdef _WIN32
    if (good)
        remove(c.path.c_str());
#endif
    good = good && !rename(beside.c_str(), c.path.c_str());
    if (!good)
        port_log("memory card: %s cannot be written", c.path.c_str());
    return good;
}
// A change of the card that is undone if it cannot be kept
template <typename F> bool change(Card &c, F &&how)
{
    std::vector<uint8_t> before = c.data;
    how();
    if (save(c))
        return true;
    c.data = before;
    return false;
}

Card *ready(int slot) { return card_state(slot) == CARD_READY ? &g_cards[slot] : nullptr; }
Open *opened(int handle) { return handle >= 2 && handle < 10 && g_open[handle - 2].used && ready(g_open[handle - 2].slot) ? &g_open[handle - 2] : nullptr; }

std::string name_of(const uint8_t *e)
{
    std::string s;
    for (int i = 10; i < 30 && e[i]; i++)
        s += (char)e[i];
    return s;
}
bool fits(const std::string &name, const std::string &pattern)
{
    for (size_t i = 0;; i++) {
        if (i < pattern.size() && pattern[i] == '*')
            return true;
        if (i >= pattern.size() || i >= name.size())
            return pattern.size() == name.size();
        if (pattern[i] != '?' && pattern[i] != name[i])
            return false;
    }
}
uint32_t find(Card &c, const std::string &name)
{
    for (uint32_t i = 1; i < BLOCKS; i++)
        if (get(entry(c, i)) == FIRST && name_of(entry(c, i)) == name)
            return i;
    return 0;
}
std::vector<uint32_t> chain(Card &c, uint32_t block)
{
    std::vector<uint32_t> all;
    while (block >= 1 && block < BLOCKS && all.size() < BLOCKS) {
        all.push_back(block);
        const uint8_t *e = entry(c, block);
        block = (e[8] | e[9] << 8) + 1;
    }
    return all;
}
}

void card_insert(int slot, const std::string &path)
{
    Card &c = g_cards[slot];
    c = Card{};
    c.path = path;
    for (Open &o : g_open)
        o.used = o.used && o.slot != slot;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f && errno != ENOENT) {            // it is there, but cannot be read now: a new card would take its place
        port_log("memory card %d: %s cannot be read", slot + 1, path.c_str());
        return;
    }
    if (!f) {
        c.data = blank();
        c.there = true;
        return;
    }
    c.data.resize(CARD + 1);
    const size_t size = fread(c.data.data(), 1, c.data.size(), f);
    fclose(f);
    c.data.resize(CARD);
    c.there = size == CARD;
    if (!c.there)
        port_log("memory card %d: %s is no card of 128 KB", slot + 1, path.c_str());
}

CardState card_state(int slot)
{
    if (slot < 0 || slot > 1 || !g_cards[slot].there)
        return CARD_NONE;
    return g_cards[slot].data[0] == 'M' && g_cards[slot].data[1] == 'C' ? CARD_READY : CARD_BLANK;
}

bool card_read_sector(int slot, uint32_t sector, uint8_t *to)
{
    if (card_state(slot) == CARD_NONE || sector >= FRAMES)
        return false;
    memcpy(to, &g_cards[slot].data[sector * FRAME], FRAME);
    return true;
}
bool card_write_sector(int slot, uint32_t sector, const uint8_t *from)
{
    if (card_state(slot) == CARD_NONE || sector >= FRAMES)
        return false;
    Card &c = g_cards[slot];
    return !memcmp(&c.data[sector * FRAME], from, FRAME) || change(c, [&] { memcpy(&c.data[sector * FRAME], from, FRAME); });
}

bool card_format(int slot)
{
    return card_state(slot) != CARD_NONE && change(g_cards[slot], [&] { g_cards[slot].data = blank(); });
}

int card_file_open(int slot, const std::string &name, uint32_t mode)
{
    Card *c = ready(slot);
    int handle = 2;
    while (handle < 10 && g_open[handle - 2].used)
        handle++;
    if (!c || handle == 10 || name.empty())
        return -1;
    uint32_t block = find(*c, name);
    if (mode & CARD_CREATE) {
        std::vector<uint32_t> room;
        const uint32_t wanted = mode >> 16;
        for (uint32_t i = 1; i < BLOCKS && room.size() < wanted; i++)
            if ((get(entry(*c, i)) & 0xF0) == FREE)
                room.push_back(i);
        if (block || !wanted || room.size() < wanted)
            return -1;
        if (!change(*c, [&] {
                for (uint32_t i = 0; i < wanted; i++)
                    set_entry(*c, room[i], i == 0 ? FIRST : i + 1 < wanted ? MIDDLE : LAST, i == 0 ? wanted * BLOCK : 0,
                              i + 1 < wanted ? room[i + 1] - 1 : 0xFFFF, i == 0 ? name : "");
            }))
            return -1;
        block = room[0];
    }
    if (!block)
        return -1;
    g_open[handle - 2] = {true, slot, chain(*c, block), 0};
    return handle;
}
int card_file_seek(int handle, int32_t offset, int from)
{
    Open *o = opened(handle);
    if (!o)
        return -1;
    const int64_t size = (int64_t)o->blocks.size() * BLOCK, to = offset + (from == 1 ? (int64_t)o->at : from == 2 ? size : 0);
    if (to < 0 || to > size)
        return -1;
    return (int)(o->at = (uint32_t)to);
}
namespace {
// How many bytes from where the file is on are in one piece, count at most; 0 at its end
uint32_t piece(const Open &o, uint32_t count, uint32_t &at)
{
    const uint32_t n = o.at / BLOCK, rest = BLOCK - o.at % BLOCK;
    if (n >= o.blocks.size())
        return 0;
    at = o.blocks[n] * BLOCK + o.at % BLOCK;
    return count < rest ? count : rest;
}
}
int card_file_read(int handle, uint8_t *to, uint32_t count)
{
    Open *o = opened(handle);
    uint32_t done = 0, at = 0;
    if (!o)
        return -1;
    while (uint32_t n = done < count ? piece(*o, count - done, at) : 0)
        memcpy(to + done, &g_cards[o->slot].data[at], n), done += n, o->at += n;
    return (int)done;
}
int card_file_write(int handle, const uint8_t *from, uint32_t count)
{
    Open *o = opened(handle);
    if (!o)
        return -1;
    Card &c = g_cards[o->slot];
    const uint32_t start = o->at;
    uint32_t done = 0, at = 0;
    if (change(c, [&] {
            while (uint32_t n = done < count ? piece(*o, count - done, at) : 0)
                memcpy(&c.data[at], from + done, n), done += n, o->at += n;
        }))
        return (int)done;
    o->at = start;
    return -1;
}
bool card_file_close(int handle)
{
    if (handle < 2 || handle > 9 || !g_open[handle - 2].used)
        return false;
    g_open[handle - 2].used = false;
    return true;
}

bool card_file_delete(int slot, const std::string &name)
{
    Card *c = ready(slot);
    const uint32_t block = c ? find(*c, name) : 0;
    return block && change(*c, [&] {
        for (uint32_t b : chain(*c, block)) {
            uint8_t *e = entry(*c, b);
            put(e, (get(e) & 0x0F) | FREE);     // the rest stays, as on the PS1
            seal(e);
        }
    });
}
bool card_file_rename(int slot, const std::string &from, const std::string &to)
{
    Card *c = ready(slot);
    const uint32_t block = c ? find(*c, from) : 0;
    if (!block || to.empty() || to.size() > 20 || find(*c, to))
        return false;
    return change(*c, [&] {
        const uint8_t *e = entry(*c, block);
        set_entry(*c, block, FIRST, get(e + 4), e[8] | e[9] << 8, to);
    });
}

bool card_find(int slot, const std::string &pattern, uint32_t block, CardFile &found)
{
    Card *c = ready(slot);
    for (uint32_t i = block ? block : 1; c && i < BLOCKS; i++) {
        const uint8_t *e = entry(*c, i);
        if (get(e) != FIRST || (!pattern.empty() && !fits(name_of(e), pattern)))
            continue;
        found = {name_of(e), get(e + 4), i};
        return true;
    }
    return false;
}

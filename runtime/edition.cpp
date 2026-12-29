// Every edition has a program of its own, and only the translated ones can be played: see TECHNICAL.md.
#include <cstring>

#include <miniz.h>

#include "disc.h"
#include "texts.h"

namespace {
#ifdef WITH_EUROPE
constexpr bool EUROPE = true;
#else
constexpr bool EUROPE = false;
#endif
#ifdef WITH_JAPAN
constexpr bool JAPAN = true;
#else
constexpr bool JAPAN = false;
#endif
struct Known {
    const char *serial;
    bool translated;
    const char *program;
    uint32_t program_crc, menus_crc;
} const KNOWN[] = {
    {"SLUS-00620", true, "SLUS_006.20", 0xA616F68F, 0x0DD14DAC},
    {"SLES-01154", EUROPE, "SLES_011.54", 0xEC7761EE, 0x10DC5F03},
    {"SLPS-01593", JAPAN, "SLPS_015.93", 0xD792A9D4, 0xED4B9678},
    {"SLPM-80298", false, nullptr, 0, 0},           // the Japanese trial disc
};
constexpr size_t PROGRAM_SIZE = 1144832;        // of each

// "BOOT = cdrom:\SLUS_006.20;1" gives SLUS-00620
std::string serial_of(const std::string &config)
{
    size_t at = config.find("BOOT");
    if (at == std::string::npos)
        return "";
    std::string name;
    for (at = config.find('=', at); at < config.size() && config[at] != '\r' && config[at] != '\n' && config[at] != ';'; at++)
        name = config[at] == '\\' || config[at] == ':' || config[at] == '=' || config[at] == '/' ? "" : name + config[at];
    std::string serial;
    for (char ch : name)
        if (ch != '.' && ch != ' ')
            serial += ch == '_' ? '-' : ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : ch;
    return serial.size() == 10 && serial[4] == '-' ? serial : "";
}
}

bool disc_serial(Disc *d, std::string &serial)
{
    std::string config;
    uint32_t lba, size;
    serial.clear();
    if (!disc_find(d, "SYSTEM.CNF", lba, size) || size >= 65536)
        return true;
    if (!disc_read_file(d, "SYSTEM.CNF", config))
        return false;
    serial = serial_of(config);
    return true;
}

Edition disc_edition(Disc *d, std::string &serial, std::string &why, std::string *program)
{
    std::string needed;
    const Known *known = nullptr;
    bool first = true;
    for (const Known &k : KNOWN)
        if (k.translated)
            needed += (first ? "" : ", ") + std::string(k.serial), first = false;
    const char *damaged = words(Text::image_damaged);
    std::string data;
    uint32_t lba, size;
    why.clear();
    if (!disc_serial(d, serial))
        return why = damaged, Edition::DAMAGED;
    for (const Known &k : KNOWN)
        if (serial == k.serial)
            known = &k;
    if (!known || !known->translated) {
        why = known ? words(Text::image_edition, {serial, needed}) : words(Text::image_other, {needed});
        return Edition::OTHER;
    }
    const struct { const char *name; size_t size; uint32_t crc; } files[] = {{known->program, PROGRAM_SIZE, known->program_crc}, {"FRONT.BIN", 0, known->menus_crc}};
    for (auto &file : files) {
        if (!disc_find(d, file.name, lba, size))
            return why = words(Text::image_other, {needed}), Edition::OTHER;
        if (!disc_read_file(d, file.name, data))
            return why = damaged, Edition::DAMAGED;
        if ((file.size && data.size() != file.size) || mz_crc32(MZ_CRC32_INIT, (const unsigned char *)data.data(), data.size()) != file.crc)
            return why = words(Text::image_changed), Edition::CHANGED;
        if (program && &file == files)
            program->swap(data);
    }
    return Edition::RIGHT;
}

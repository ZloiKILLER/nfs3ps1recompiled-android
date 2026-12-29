// The disc image, whatever its name: CHD; BIN, IMG, MDF, NRG with sectors of 2352 or 2336 bytes, with subcode or without; the same as ECM;
// PBP; ISO. A CUE, CCD or MDS is not needed: the game has one data track.
#pragma once
#include <cstdint>
#include <string>

struct Disc;

// nullptr and the reason in `error` if there is no readable PS1 disc at `path`.
Disc *disc_open(const char *path, std::string &error);
void disc_close(Disc *d);
uint32_t disc_sectors(const Disc *d);
// false for an image of the files' data alone (ISO): the sound of the movies is not in it.
bool disc_whole(const Disc *d);
// A sector as it is on the disc: sync, header with its MSF address, subheader, data. A CHD drops sync and ECC where it can make them again:
// the sync is made again here, ECC and EDC may be zero. false past the end or if the image is damaged.
bool disc_read_raw(Disc *d, uint32_t lba, uint8_t out[2352]);
// From here on a thread of its own reads on behind the last sector asked for, so that the game does not wait for the phone's storage and the
// unpacking in the middle of a picture.
void disc_ahead(Disc *d);
// Whether the sector can be had at once. If not that thread is on it, and one may ask again later or read it all the same.
bool disc_ready(Disc *d, uint32_t lba);
// A file of the ISO volume by its path without the version, "FRONT.BIN" or "MOVIES/TITLEAV.XA"; letter case does not matter.
bool disc_find(Disc *d, const char *path, uint32_t &lba, uint32_t &size);
// The whole of a file, from the 2048-byte data of its sectors.
bool disc_read_file(Disc *d, const char *path, std::string &out);

// "SLUS-00620", "" if the disc does not say; by its SYSTEM.CNF alone, so at once. false: it cannot be read.
bool disc_serial(Disc *d, std::string &serial);
// Which game and edition it is, by the disc's SYSTEM.CNF and the program itself.
enum class Edition { RIGHT, CHANGED, OTHER, DAMAGED };
// `why` says it in words for the player if it is not the one the port is made of; `serial` is as on the disc's cover, "SLUS-00620", if there is one.
// `program`: that file of a right one, as it has been read and checked.
Edition disc_edition(Disc *d, std::string &serial, std::string &why, std::string *program = nullptr);

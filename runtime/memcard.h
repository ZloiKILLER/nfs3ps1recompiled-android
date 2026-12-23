// The two memory cards: 128 KB each, one file for each, byte for byte as on the PS1 (what emulators call .mcr or .mcd).
#pragma once
#include <cstdint>
#include <string>

enum CardState { CARD_NONE, CARD_BLANK, CARD_READY };       // not there; there, but not formatted; good

// Before the game runs. A file that is not there yet is a new, formatted card; it is made when something is written. One that is no card is
// left alone, and the slot stays empty.
void card_insert(int slot, const std::string &path);
CardState card_state(int slot);

// Sectors of 128 bytes, 1024 of them
bool card_read_sector(int slot, uint32_t sector, uint8_t *to);
bool card_write_sector(int slot, uint32_t sector, const uint8_t *from);

// Files as the BIOS knows them. A handle is from 2 on, -1: failed. Changes are on the disk when the function returns.
constexpr uint32_t CARD_READ = 1, CARD_WRITE = 2, CARD_CREATE = 0x200;      // and the number of blocks of 8 KB in the upper half
int card_file_open(int slot, const std::string &name, uint32_t mode);
int card_file_seek(int handle, int32_t offset, int from);                   // from: 0 the start, 1 where it is, 2 the end
int card_file_read(int handle, uint8_t *to, uint32_t count);
int card_file_write(int handle, const uint8_t *from, uint32_t count);
bool card_file_close(int handle);
bool card_file_delete(int slot, const std::string &name);
bool card_file_rename(int slot, const std::string &from, const std::string &to);
bool card_format(int slot);

struct CardFile { std::string name; uint32_t size, block; };
// The first file from that block (1-15) on that the pattern fits: ? is any letter, * any end
bool card_find(int slot, const std::string &pattern, uint32_t block, CardFile &found);

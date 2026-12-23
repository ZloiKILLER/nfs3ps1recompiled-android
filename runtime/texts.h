// What the player is told by the native side. Here it stands in English; the application gives the same texts in the launcher's language
// (Texts.java has them in this order, tests/test_launcher.py compares the two and the English).
#pragma once
#include <initializer_list>
#include <string>

#define TEXTS(T) \
    T(image_broken, "The image is damaged or incomplete.") \
    T(image_not_ps1, "This isn't a PlayStation disc image.") \
    T(image_not_cd, "This isn't a CD image.") \
    T(image_discs, "This PBP contains several discs. You need one with just this game.") \
    T(image_pbp, "There's no PlayStation game in this PBP.") \
    T(image_locked, "This PBP is from the PlayStation Store and is encrypted, so it won't work.") \
    T(image_archive, "This is an archive. Unpack it and choose the image inside.") \
    T(image_cso, "CSO and ZSO are PSP and PS2 formats. Convert the image to CHD or BIN.") \
    T(image_sheet, "This file only describes the image. Choose the large file next to it: BIN, IMG or MDF.") \
    T(image_missing, "Image file not found.") \
    T(image_closed, "Couldn't open the image file.") \
    T(image_unread, "Couldn't read the image file.") \
    T(image_parent, "This CHD only works together with another image. You need a complete one.") \
    T(image_chd, "This type of CHD isn't supported.") \
    T(image_other, "This is a different game. You need Need for Speed III: Hot Pursuit (%1$s).") \
    T(image_edition, "This version (%1$s) isn't supported. These ones are: %2$s.") \
    T(image_damaged, "The image is damaged: some of the game files can't be read. Try copying it again.") \
    T(image_changed, "This image has been modified (translated or patched) or is damaged. You need the original.") \
    T(stopped, "The game has stopped.\n%1$s\n\nYou can send the logs to the developer: Data → Logs.") \
    T(stopped_graphics, "Couldn't restore the graphics after you returned to the game.") \
    T(start_failed, "Couldn't start the game: %1$s") \
    T(start_no_image, "No disc image selected. Choose one in the launcher.") \
    T(start_no_graphics, "Couldn't start the graphics. You can send the logs to the developer: Data → Logs.")

enum class Text {
#define T(name, english) name,
    TEXTS(T)
#undef T
    COUNT
};

inline std::string g_texts[(int)Text::COUNT] = {
#define T(name, english) english,
    TEXTS(T)
#undef T
};

inline const char *words(Text text) { return g_texts[(int)text].c_str(); }

// With what is put in for %1$s, %2$s
inline std::string words(Text text, std::initializer_list<std::string> parts)
{
    std::string all = g_texts[(int)text];
    int number = 1;
    for (const std::string &part : parts) {
        const std::string mark = "%" + std::to_string(number++) + "$s";
        if (const size_t at = all.find(mark); at != std::string::npos)
            all.replace(at, mark.size(), part);
    }
    return all;
}

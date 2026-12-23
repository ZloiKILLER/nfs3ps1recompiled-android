package dev.nfs3ps1.port;

import java.util.Arrays;

/** The files of memory cards that emulators and adapters write. The port's own are plain ones (runtime/memcard.h). */
final class MemoryCard
{
    static final int SIZE = 128 * 1024, BLOCKS = 15;
    /** The largest file that can be one, with what some put before or after the card. */
    static final int MOST = SIZE + 8192;
    /* Where the card begins: plain; Virtual Game Station; PSP and PS3; DexDrive. */
    private static final int[] STARTS = { 0, 64, 128, 3904 };

    private MemoryCard() {}

    /** The card in the file, or null if there is none. */
    static byte[] read(byte[] file)
    {
        for (int start : STARTS)
            if (file.length >= start + SIZE && file[start] == 'M' && file[start + 1] == 'C')
                return Arrays.copyOfRange(file, start, start + SIZE);
        return null;
    }

    /** How many of its blocks have something saved in them. */
    static int used(byte[] card)
    {
        int count = 0;
        for (int block = 1; block <= BLOCKS; block++)
            if ((card[block * 128] & 0xF0) == 0x50)
                count++;
        return count;
    }
}

package dev.nfs3ps1.port;

import android.content.Context;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/** The disc image to play, of those in the game's folder. */
final class GameImage
{
    enum State { FOUND, NONE, SEVERAL }

    /** The image that is played; null if there is none, or several and none of them is chosen. */
    final File file;
    /** The names of all that are there, in order. */
    final List<String> names;
    final String folder;
    final State state;

    private GameImage(File file, List<String> names, String folder)
    {
        this.file = file;
        this.names = names;
        this.folder = folder;
        state = file != null ? State.FOUND : names.isEmpty() ? State.NONE : State.SEVERAL;
    }

    static GameImage find(Context context)
    {
        File folder = context.getExternalFilesDir(null);    // it makes the folder
        if (folder == null)
            return new GameImage(null, new ArrayList<>(), "");
        // Something as small as a memory card is no disc, whatever its name.
        File[] files = folder.listFiles(file -> !ImageSource.kind(file.getName()).isEmpty() && file.length() > 1 << 20 && file.isFile());
        List<String> names = new ArrayList<>();
        if (files != null)
            for (File file : files)
                names.add(file.getName());
        Collections.sort(names, String.CASE_INSENSITIVE_ORDER);      // List.sort is of Android 7
        String name = pick(names, GamePreferences.get(context).getString(GamePreferences.IMAGE, ""));
        return new GameImage(name == null ? null : new File(folder, name), names, folder.getPath());
    }

    /** The one the player has chosen; or the one an earlier version of the launcher brought in ("game."); or the only one. */
    static String pick(List<String> names, String chosen)
    {
        if (names.contains(chosen))
            return chosen;
        for (String kind : ImageSource.KINDS)
            if (names.contains("game." + kind))
                return "game." + kind;
        return names.size() == 1 ? names.get(0) : null;
    }

    /** Where an image that is brought in goes: every one is kept, named by its edition. One of the same edition, kind and size is the same image. */
    static File place(File folder, String serial, String kind, long size)
    {
        for (int number = 1; ; number++)
        {
            File file = new File(folder, serial + (number == 1 ? "" : "-" + number) + "." + kind);
            if (!file.exists() || (file.isFile() && file.length() == size))
                return file;
        }
    }

    /** What the image is: runtime/edition.cpp. */
    static final class Check
    {
        /** It is the game this port is made of. */
        final boolean right;
        final String serial;
        /** Why it cannot be played, in the launcher's language. */
        final String why;
        /** The sound of the movies is in it. */
        final boolean whole;

        Check(boolean right, String serial, String why, boolean whole)
        {
            this.right = right;
            this.serial = serial;
            this.why = why;
            this.whole = whole;
        }
    }

    /** Reads the image, so not on the UI's thread. `texts`: Texts.of(). */
    static Check check(File file, String[] texts)
    {
        System.loadLibrary("image");
        String[] answer = nativeCheck(file.getPath().getBytes(StandardCharsets.UTF_8), texts);
        return new Check(answer[0].equals("0"), answer[1], answer[2], answer[3].equals("1"));
    }

    /** Which edition the image to play is, "" if there is none. Quick enough for the UI's thread: the game itself looks whether the rest is right. */
    static String serial(Context context)
    {
        GameImage image = find(context);
        if (image.file == null)
            return "";
        System.loadLibrary("image");
        return nativeSerial(image.file.getPath().getBytes(StandardCharsets.UTF_8));
    }

    private static native String nativeSerial(byte[] path);
    private static native String[] nativeCheck(byte[] path, String[] texts);
}

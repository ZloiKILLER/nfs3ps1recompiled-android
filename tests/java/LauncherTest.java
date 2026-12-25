package dev.nfs3ps1.port;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** The launcher's parts that need no phone. Run by tests/test_launcher.py. */
final class LauncherTest
{
    private static int failed;

    private static void same(String what, Object wanted, Object got)
    {
        if (wanted == null ? got == null : wanted.equals(got))
            return;
        failed++;
        System.out.println(what + ": wanted " + wanted + ", got " + got);
    }

    private static byte[] zip(Object... files) throws IOException
    {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(out))
        {
            for (int i = 0; i < files.length; i += 2)
            {
                zip.putNextEntry(new ZipEntry((String) files[i]));
                zip.write((byte[]) files[i + 1]);
            }
        }
        return out.toByteArray();
    }

    /** "kind", and " same" if the image comes out whole and everything of the file was counted. */
    private static String opened(byte[] file, String name, byte[] image)
    {
        try (ImageSource source = ImageSource.open(new ByteArrayInputStream(file), name))
        {
            byte[] got = source.data.readAllBytes();
            boolean counted = file == image ? source.read() == file.length : source.read() > file.length / 2 && source.read() <= file.length;
            return source.kind + (Arrays.equals(got, image) && counted ? " same" : " other " + got.length + " " + source.read());
        }
        catch (ImageSource.Refused e)
        {
            return e.why.name();
        }
        catch (IOException e)
        {
            return e.toString();
        }
    }

    /** The rate that a screen with these is asked for, 0 if it is left as it is. */
    private static float asked(int rate, float now, float... modes)
    {
        float best = 0;
        for (float mode : modes)
            if (ScreenRate.better(rate, mode, best))
                best = mode;
        return ScreenRate.asked(rate, now) ? best : 0;
    }

    private static void screens()
    {
        int max = GamePreferences.RATE_MAX;
        same("60 on 120 Hz", 0f, asked(60, 120.44f, 60, 96, 120.44f));
        same("60 on 59.94 Hz", 0f, asked(60, 59.94f, 50, 59.94f));
        same("60 on 144 Hz", 60f, asked(60, 144, 144, 60, 90, 120));
        same("60 on 90 Hz, no other", 90f, asked(60, 90, 90));
        same("30 on 90 Hz", 0f, asked(30, 90, 60, 90));
        same("120 on 60 Hz", 120f, asked(120, 60, 60, 90, 120, 144));
        same("120, but there are only slower ones", 90f, asked(120, 60, 60, 90));
        same("120 with 144 Hz", 144f, asked(120, 60, 60, 90, 144));
        same("max", 165f, asked(max, 60, 60, 165, 90, 120));
        same("max on a plain screen", 60f, asked(max, 60, 60));

        same("a Redmi", true, XiaomiScreen.made("Xiaomi", "Redmi") && XiaomiScreen.made("XIAOMI", "POCO"));
        same("no Xiaomi", false, XiaomiScreen.made("samsung", "samsung") || XiaomiScreen.made(null, null));
        same("PowerKeeper, 120", 120, XiaomiScreen.rate(true, 120.44f));
        same("PowerKeeper, 60 and any", 0, XiaomiScreen.rate(true, 60.2f) + XiaomiScreen.rate(true, 0));
        same("no PowerKeeper", 0, XiaomiScreen.rate(false, 144));
    }

    private static void images() throws IOException
    {
        byte[] image = new byte[300000], text = "FILE \"a.bin\"".getBytes();
        new Random(1).nextBytes(image);
        same("plain", "chd same", opened(image, "NFS 3.CHD", image));
        same("no ending", "bin same", opened(image, "document", image));
        same("unknown ending", "bin same", opened(image, "x.dat", image));
        same("zip", "img same", opened(zip("Disc/", new byte[0], "Disc/a.cue", text, "Disc/a.IMG", image, "b.txt", text), "x.zip", image));
        same("zip with a folder that has a dot", "EMPTY_ZIP", opened(zip("a.bin/readme", text), "x.zip", image));
        same("zip without an image", "EMPTY_ZIP", opened(zip("a.txt", text), "x.zip", image));
        same("rar", "ARCHIVE", opened("Rar!\032\7\0.....".getBytes("ISO-8859-1"), "x.bin", image));
        same("7z", "ARCHIVE", opened("7z\u00BC\u00AF\u0027\u001C....".getBytes("ISO-8859-1"), "x.7z", image));
        same("nothing in it", "bin same", opened(new byte[0], "a.bin", new byte[0]).replace("other 0 0", "same"));
        same("shorter than a head", "bin", opened(new byte[] { 'P', 'K' }, "a.bin", image).split(" ")[0]);
        same("kind", "ecm", ImageSource.kind("a.bin.ecm"));
        same("kind of a hidden file", "", ImageSource.kind(".bin"));
        same("kind of the import", "", ImageSource.kind("import.part"));

        same("only one", "x.iso", GameImage.pick(List.of("x.iso"), ""));
        same("none", null, GameImage.pick(List.of(), "game.bin"));
        same("several", null, GameImage.pick(List.of("a.bin", "b.chd"), ""));
        same("chosen", "b.chd", GameImage.pick(List.of("a.bin", "b.chd", "game.bin"), "b.chd"));
        same("chosen one is gone", "game.bin", GameImage.pick(List.of("a.bin", "game.bin"), "b.chd"));
        same("both", "game.chd", GameImage.pick(List.of("game.bin", "game.chd"), ""));
    }

    /** An image that is brought in puts out no other one. */
    private static void places() throws IOException
    {
        java.io.File folder = java.nio.file.Files.createTempDirectory("images").toFile();
        same("first of its edition", "SLES-01154.chd", GameImage.place(folder, "SLES-01154", "chd", 5).getName());
        java.nio.file.Files.write(new java.io.File(folder, "SLES-01154.chd").toPath(), new byte[5]);
        same("the same one again", "SLES-01154.chd", GameImage.place(folder, "SLES-01154", "chd", 5).getName());
        same("another one of the edition", "SLES-01154-2.chd", GameImage.place(folder, "SLES-01154", "chd", 6).getName());
        same("another kind", "SLES-01154.iso", GameImage.place(folder, "SLES-01154", "iso", 5).getName());
        same("another edition", "SLPS-01593.chd", GameImage.place(folder, "SLPS-01593", "chd", 5).getName());
        java.nio.file.Files.write(new java.io.File(folder, "SLES-01154-2.chd").toPath(), new byte[6]);
        same("a third one", "SLES-01154-3.chd", GameImage.place(folder, "SLES-01154", "chd", 7).getName());
        for (java.io.File file : folder.listFiles())
            file.delete();
        folder.delete();
    }

    private static void cards()
    {
        byte[] card = new byte[MemoryCard.SIZE];
        card[0] = 'M';
        card[1] = 'C';
        int[] states = { 0x51, 0x52, 0x53, 0xA0, 0xA1, 0xA2, 0xA3, 0x51 };
        for (int i = 0; i < states.length; i++)
            card[128 * (i + 1)] = (byte) states[i];
        same("used", 4, MemoryCard.used(card));
        for (int start : new int[] { 0, 64, 128, 3904 })
        {
            byte[] file = new byte[start + MemoryCard.SIZE];
            System.arraycopy(card, 0, file, start, card.length);
            same("card at " + start, true, Arrays.equals(card, MemoryCard.read(file)));
        }
        same("cut card", null, MemoryCard.read(Arrays.copyOf(card, card.length - 1)));
        same("no card", null, MemoryCard.read(new byte[MemoryCard.SIZE]));
        same("empty file", null, MemoryCard.read(new byte[0]));
    }

    private static String slots(String first, String second, String... attached)
    {
        java.util.ArrayList<GamepadSlots.Pad> pads = new java.util.ArrayList<>();
        for (String pad : attached)
            pads.add(new GamepadSlots.Pad(pads.size(), pad, pad));
        GamepadSlots.Pad[] got = GamepadSlots.resolve(new String[] { first, second }, pads);
        return (got[0] == null ? "-" : got[0].name) + " " + (got[1] == null ? "-" : got[1].name);
    }

    private static void gamepads()
    {
        same("SDL's sum of a descriptor", 0xBB3D, GamepadSlots.sum("123456789"));
        same("one pad", "a -", slots("", "", "a"));
        same("two pads", "a b", slots("", "", "a", "b"));
        same("one pad for the second player", "- a", slots("", "a", "a"));
        same("swapped", "b a", slots("b", "a", "a", "b"));
        same("the first one's is away", "- b", slots("a", "", "b"));
        same("the second one's is away", "b -", slots("", "a", "b"));
    }

    private static void updates() throws Exception
    {
        String page = "https://github.com/" + AppUpdater.REPOSITORY + "/releases/tag/";
        same("a tag", "v0.02", AppUpdater.tagIn(page + "v0.02"));
        same("a tag without v", "0.1", AppUpdater.tagIn(page + "0.1"));
        same("no version", null, AppUpdater.tagIn(page + "nightly"));
        same("no release yet", null, AppUpdater.tagIn("https://github.com/" + AppUpdater.REPOSITORY + "/releases"));
        same("another project", null, AppUpdater.tagIn("https://github.com/someone/else/releases/tag/v9"));
        same("no answer", null, AppUpdater.tagIn(null));
        same("newer", true, AppUpdater.isNewer("0.02", "0.01"));
        same("decimals", true, AppUpdater.isNewer("0.1", "0.09"));
        same("the same", false, AppUpdater.isNewer("0.020", "0.02"));
        same("older", false, AppUpdater.isNewer("0.01", "0.02"));
        same("no number", false, AppUpdater.isNewer("next", "0.02"));
        same("notes", "For players\n\u2022 Speed: faster\n  \u2022 a_b", AppUpdater.plainNotes("## For players\r\n- **Speed:** `faster`\r\n  * a_b\r\n"));

        java.security.KeyStore none = java.security.KeyStore.getInstance(java.security.KeyStore.getDefaultType());
        none.load(null, null);
        try (java.io.InputStream roots = new java.io.FileInputStream(System.getProperty("roots")))
        {
            same("certificates for Android 6 and 7", true, AppUpdater.trusting(none, roots) != null);
        }
    }

    public static void main(String[] args) throws Exception
    {
        images();
        screens();
        places();
        cards();
        gamepads();
        updates();
        System.out.println(failed == 0 ? "all right" : failed + " failed");
        System.exit(failed == 0 ? 0 : 1);
    }
}

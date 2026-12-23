package dev.nfs3ps1.port;

import android.annotation.TargetApi;
import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Build;
import android.text.TextUtils;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * What the Logs screen exports and clears, as in nfs3recompiled: the game's own game.log (runtime/journal.h), the app's lines of the system log,
 * what Android has on record of how the app's processes last ended, and a few lines about the device and the settings. One zip.
 */
final class LogBundle
{
    private static final int MOST = 8 << 20, EXITS = 10;

    private LogBundle() {}

    /** The log files there are now. */
    static List<File> files(Context context)
    {
        List<File> found = new ArrayList<>();
        File folder = context.getExternalFilesDir(null);
        File log = new File(folder, "game.log");
        if (folder != null && log.isFile())
            found.add(log);
        return found;
    }

    static long bytes(List<File> files)
    {
        long total = 0;
        for (File file : files)
            total += file.length();
        return total;
    }

    /** The zip, written to `out`. */
    static void write(Context context, OutputStream out) throws IOException
    {
        try (ZipOutputStream zip = new ZipOutputStream(out))
        {
            put(zip, "device.txt", device(context).getBytes(StandardCharsets.UTF_8));
            byte[] log = logcat();
            if (log.length > 0)
                put(zip, "logcat.txt", log);
            if (Build.VERSION.SDK_INT >= 30)
                putExits(context, zip);
            byte[] buffer = new byte[64 << 10];
            for (File file : files(context))
            {
                zip.putNextEntry(new ZipEntry("logs/" + file.getName()));
                try (InputStream in = new FileInputStream(file))
                {
                    int count;
                    while ((count = in.read(buffer)) > 0)
                        zip.write(buffer, 0, count);
                }
                zip.closeEntry();
            }
        }
    }

    /** Deletes the log files and asks the system to forget the app's lines (it may say no). */
    static void clear(Context context)
    {
        for (File file : files(context))
            file.delete();
        try
        {
            new ProcessBuilder("logcat", "-c").redirectErrorStream(true).start().waitFor();
        }
        catch (IOException | InterruptedException e)
        {
            // the lines stay, then
        }
    }

    private static void put(ZipOutputStream zip, String name, byte[] data) throws IOException
    {
        zip.putNextEntry(new ZipEntry(name));
        zip.write(data);
        zip.closeEntry();
    }

    /** The app's lines of the system log: Android lets an app read its own. */
    private static byte[] logcat()
    {
        try
        {
            Process process = new ProcessBuilder("logcat", "-d", "-v", "threadtime").redirectErrorStream(true).start();
            try (InputStream in = process.getInputStream())
            {
                return read(in);
            }
            finally
            {
                process.destroy();
            }
        }
        catch (IOException e)
        {
            return new byte[0];
        }
    }

    private static byte[] read(InputStream in) throws IOException
    {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buffer = new byte[64 << 10];
        int count;
        while (out.size() < MOST && (count = in.read(buffer)) > 0)
            out.write(buffer, 0, count);
        return out.toByteArray();
    }

    /** exits.txt: how the app's processes last ended, as Android keeps it from 11 on. With it, where there is one, the trace of a freeze (text) or
     * of a native crash (a tombstone, protobuf). */
    @TargetApi(30)
    private static void putExits(Context context, ZipOutputStream zip) throws IOException
    {
        List<ApplicationExitInfo> exits;
        try
        {
            ActivityManager activities = (ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE);
            exits = activities.getHistoricalProcessExitReasons(context.getPackageName(), 0, EXITS);
        }
        catch (RuntimeException refused)
        {
            put(zip, "exits.txt", ("not told: " + refused + "\n").getBytes(StandardCharsets.UTF_8));
            return;
        }
        SimpleDateFormat time = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT);
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < exits.size(); ++i)
        {
            ApplicationExitInfo exit = exits.get(i);
            text.append(i + 1).append(". ").append(time.format(new Date(exit.getTimestamp()))).append(' ').append(exit.getProcessName())
                .append(": ").append(reason(exit.getReason())).append(", status ").append(exit.getStatus())
                .append(", importance ").append(exit.getImportance()).append(", memory ").append(exit.getPss()).append(" KB pss, ")
                .append(exit.getRss()).append(" KB rss");
            if (exit.getDescription() != null)
                text.append("\n   ").append(exit.getDescription());
            boolean freeze = exit.getReason() == ApplicationExitInfo.REASON_ANR;
            if (freeze || Build.VERSION.SDK_INT >= 31 && exit.getReason() == ApplicationExitInfo.REASON_CRASH_NATIVE)
            {
                String name = "exit-" + (i + 1) + (freeze ? "-anr.txt" : "-tombstone.pb");
                byte[] trace = new byte[0];
                try (InputStream in = exit.getTraceInputStream())
                {
                    if (in != null)
                        trace = read(in);
                }
                catch (IOException | RuntimeException e)
                {
                    text.append("\n   no trace: ").append(e);
                }
                if (trace.length > 0)
                {
                    put(zip, name, trace);
                    text.append("\n   trace: ").append(name);
                }
            }
            text.append('\n');
        }
        put(zip, "exits.txt", text.toString().getBytes(StandardCharsets.UTF_8));
    }

    private static String reason(int reason)
    {
        switch (reason)
        {
        case ApplicationExitInfo.REASON_EXIT_SELF: return "ended itself";
        case ApplicationExitInfo.REASON_SIGNALED: return "killed by a signal";
        case ApplicationExitInfo.REASON_LOW_MEMORY: return "killed for low memory";
        case ApplicationExitInfo.REASON_CRASH: return "Java crash";
        case ApplicationExitInfo.REASON_CRASH_NATIVE: return "native crash";
        case ApplicationExitInfo.REASON_ANR: return "froze (ANR)";
        case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "failed to start";
        case ApplicationExitInfo.REASON_PERMISSION_CHANGE: return "a permission changed";
        case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "too much used";
        case ApplicationExitInfo.REASON_USER_REQUESTED: return "ended by the player";
        case ApplicationExitInfo.REASON_USER_STOPPED: return "the user stopped";
        case ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "a dependency died";
        default: return "reason " + reason;
        }
    }

    private static String device(Context context)
    {
        StringBuilder text = new StringBuilder();
        try
        {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            text.append("app: ").append(info.packageName).append(' ').append(info.versionName).append('\n');
        }
        catch (PackageManager.NameNotFoundException e)
        {
            // this app is always there
        }
        text.append("device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL).append(" (").append(Build.DEVICE).append(")\n");
        text.append("android: ").append(Build.VERSION.RELEASE).append(" (API ").append(Build.VERSION.SDK_INT).append(")\n");
        text.append("abi: ").append(TextUtils.join(", ", Build.SUPPORTED_ABIS)).append('\n');
        text.append("language: ").append(Language.current(context)).append('\n');
        text.append("the game starts with: ").append(TextUtils.join(" ", GamePreferences.arguments(context))).append('\n');
        return text.toString();
    }
}

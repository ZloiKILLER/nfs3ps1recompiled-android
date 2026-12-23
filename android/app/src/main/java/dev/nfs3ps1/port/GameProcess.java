package dev.nfs3ps1.port;

import android.app.ActivityManager;
import android.content.Context;

import java.util.List;

/** Whether the game's process (":game" in the manifest) is there. Android tells an app about its own processes. */
final class GameProcess
{
    private GameProcess() {}

    static boolean running(Context context)
    {
        ActivityManager activities = (ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE);
        List<ActivityManager.RunningAppProcessInfo> processes = activities == null ? null : activities.getRunningAppProcesses();
        if (processes == null)
            return false;
        String name = context.getPackageName() + ":game";
        for (ActivityManager.RunningAppProcessInfo process : processes)
            if (name.equals(process.processName))
                return true;
        return false;
    }
}

package dev.nfs3ps1.port;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

/** Keeps the game's process alive while the game is in the background.
 *
 *  The game cannot save a race and pick it up again: when Android, short of
 *  memory, ends a process it does not see working, the race and the picture are
 *  gone and the player comes back to a game started over.  A foreground
 *  service in the game's process (":game", the manifest) tells Android the
 *  process is in use, and it is spared all but the worst shortage.
 *
 *  GameActivity starts it in onCreate -- the game in front, which Android asks
 *  of a foreground service's start -- and stops it in onDestroy; the process
 *  ends with the game anyway.  Its notification needs no permission to keep
 *  the process: without POST_NOTIFICATIONS (Android 13 on) it is only not
 *  shown in the shade.  Tapping it brings the game back. */
public final class GameKeepAlive extends Service
{
    private static final String CHANNEL = "game_running";
    private static final int NOTIFICATION = 1;

    @Override
    protected void attachBaseContext(Context context)
    {
        super.attachBaseContext(Language.wrap(context));
    }

    static void start(Context context)
    {
        try
        {
            Intent intent = new Intent(context, GameKeepAlive.class);
            if (Build.VERSION.SDK_INT >= 26)
                context.startForegroundService(intent);
            else
                context.startService(intent);
        }
        catch (RuntimeException refused)
        {
            // Started from the background or refused by the system: the game plays on without it.
            Log.w("nfs3ps1", "not started: " + refused);
        }
    }

    static void stop(Context context)
    {
        context.stopService(new Intent(context, GameKeepAlive.class));
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId)
    {
        NotificationManager manager = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (Build.VERSION.SDK_INT >= 26 && manager != null)
        {
            NotificationChannel channel = new NotificationChannel(CHANNEL,
                getString(R.string.game_running_title), NotificationManager.IMPORTANCE_MIN);
            channel.setShowBadge(false);
            manager.createNotificationChannel(channel);
        }
        Intent back = new Intent(this, GameActivity.class)
            .setFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent tap = PendingIntent.getActivity(this, 0, back,
            PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        Notification.Builder builder = Build.VERSION.SDK_INT >= 26
            ? new Notification.Builder(this, CHANNEL) : new Notification.Builder(this);
        Notification notification = builder
            .setSmallIcon(R.drawable.ic_game_running)
            .setContentTitle(getString(R.string.game_running_title))
            .setContentText(getString(R.string.game_running_text))
            .setContentIntent(tap)
            .setOngoing(true)
            .setShowWhen(false)
            .build();
        try
        {
            if (Build.VERSION.SDK_INT >= 34)
                startForeground(NOTIFICATION, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            else
                startForeground(NOTIFICATION, notification);
        }
        catch (RuntimeException refused)
        {
            Log.w("nfs3ps1", "not in the foreground: " + refused);
            stopSelf();
            return START_NOT_STICKY;
        }
        // Not brought back by itself: the game's own start brings it.
        return START_NOT_STICKY;
    }

    /** The player swiped the game away from the recent apps: the game goes with it. */
    @Override
    public void onTaskRemoved(Intent rootIntent)
    {
        stopSelf();
        super.onTaskRemoved(rootIntent);
    }

    @Override
    public IBinder onBind(Intent intent)
    {
        return null;
    }
}

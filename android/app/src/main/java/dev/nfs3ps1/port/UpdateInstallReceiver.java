package dev.nfs3ps1.port;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.os.Build;
import android.util.Log;
import android.widget.Toast;

/** The installer's answer to AppUpdater.install: the window the player has to confirm in, shown; a failure, said. On success Android replaces the
 * app and ends its processes, so nothing is left to do. */
public final class UpdateInstallReceiver extends BroadcastReceiver
{
    @Override
    @SuppressWarnings("deprecation")
    public void onReceive(Context context, Intent intent)
    {
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION)
        {
            Intent confirm = Build.VERSION.SDK_INT >= 33 ? intent.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class)
                : (Intent) intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null)
                context.startActivity(confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            return;
        }
        if (status == PackageInstaller.STATUS_SUCCESS || status == PackageInstaller.STATUS_FAILURE_ABORTED)
            return;
        String message = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
        Log.w("UpdateInstall", "Install failed: " + status + " " + message);
        Toast.makeText(context, Language.wrap(context).getString(R.string.update_failed, message != null ? message : String.valueOf(status)), Toast.LENGTH_LONG).show();
    }
}

package net.lab.agent;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/** Starts the agent again after a reboot, if it was running before. */
public class BootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        if (Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())
                && Setup.prefs(context).getBoolean("running", false)) {
            context.startForegroundService(new Intent(context, AgentService.class));
        }
    }
}

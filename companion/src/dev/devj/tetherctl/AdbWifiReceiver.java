package dev.devj.tetherctl;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/**
 * Not exported: only the system reaches it, at boot and after an app update,
 * both of which drop scheduled content-trigger jobs. See {@link AdbWifi}.
 */
public class AdbWifiReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (!AdbWifi.keepOn(ctx) || !AdbWifi.hasPermission(ctx)) return;
        String action = intent.getAction();
        if (Intent.ACTION_BOOT_COMPLETED.equals(action)) {
            // Network handles restart after boot; an old one could match by chance.
            AdbWifi.forgetNetwork(ctx);
            AdbWifi.schedule(ctx, true);
        } else if (Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)) {
            AdbWifi.schedule(ctx, false);
        }
    }
}

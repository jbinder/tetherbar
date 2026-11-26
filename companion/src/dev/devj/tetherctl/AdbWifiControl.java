package dev.devj.tetherctl;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Process;

/**
 * Receives {@code dev.devj.tetherctl.ADB_WIFI} with {@code state=on|off|status}:
 * switches keeping Wireless debugging on (see {@link AdbWifi}), or reports it.
 *
 * The manifest guards it with android.permission.DUMP, which the adb shell
 * holds and ordinary apps cannot get, so no other app on the phone can switch
 * it on. Result code 1 = ok, 2 = failed, with a message in the result data.
 *
 * {@code on} also writes the setting right away if Wi-Fi is connected.
 * {@code off} only stops watching; it leaves the setting as it is.
 */
public class AdbWifiControl extends BroadcastReceiver {
    private static final int OK = 1;
    private static final int FAIL = 2;

    @Override
    public void onReceive(Context ctx, Intent intent) {
        String state = intent.getStringExtra("state");
        int user = Process.myUid() / 100000;   // Android user id (PER_USER_RANGE)

        if ("on".equals(state)) {
            if (!AdbWifi.hasPermission(ctx)) {
                reply(FAIL, "WRITE_SECURE_SETTINGS not granted in user " + user
                        + " (pm grant --user " + user + " " + ctx.getPackageName()
                        + " android.permission.WRITE_SECURE_SETTINGS)");
                return;
            }
            AdbWifi.setKeepOn(ctx, true);
            AdbWifi.forgetNetwork(ctx);
            AdbWifi.schedule(ctx, true);
            reply(OK, "keeping Wireless debugging on (user " + user + ")");
        } else if ("off".equals(state)) {
            AdbWifi.setKeepOn(ctx, false);
            AdbWifi.cancel(ctx);
            reply(OK, "no longer keeping Wireless debugging on (user " + user + ")");
        } else if ("status".equals(state)) {
            int now = AdbWifi.current(ctx);
            reply(OK, "keep_on=" + AdbWifi.keepOn(ctx)
                    + " permission=" + AdbWifi.hasPermission(ctx)
                    + " watching=" + AdbWifi.watching(ctx)
                    + " adb_wifi_enabled=" + (now < 0 ? "unreadable" : now)
                    + " user=" + user);
        } else {
            reply(FAIL, "usage: --es state on|off|status");
        }
    }

    private void reply(int code, String msg) {
        setResultCode(code);
        setResultData(msg);
    }
}

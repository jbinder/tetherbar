package dev.devj.tetherctl;

import android.Manifest;
import android.app.job.JobInfo;
import android.app.job.JobScheduler;
import android.content.ComponentName;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;

/**
 * Keeps Android's "Wireless debugging" setting on across Wi-Fi changes and
 * reboots.
 *
 * Android writes {@code adb_wifi_enabled = 0} whenever Wi-Fi disconnects or the
 * BSSID changes, and at boot. On a network the phone already trusts ("Always
 * allow on this network"), writing 1 back brings it up again without a prompt.
 * Writing a global setting needs WRITE_SECURE_SETTINGS, which adb can grant:
 * {@code pm grant --user 0 dev.devj.tetherctl android.permission.WRITE_SECURE_SETTINGS}.
 *
 * Trigger: two JobScheduler jobs, both requiring a Wi-Fi network, so nothing
 * needs to stay running.
 * <ul>
 * <li>{@link #JOB_WATCH} also has a content trigger on the setting itself. When
 *     Android clears it on disconnect, the job becomes due and runs as soon as
 *     the next Wi-Fi is up. Content-trigger jobs are one-shot and cannot be
 *     persisted, so it is rescheduled after every run, at boot and after an
 *     update.</li>
 * <li>{@link #JOB_NOW} runs once on the next Wi-Fi, for boot (the reset happens
 *     before we can watch it) and for switching the feature on.</li>
 * </ul>
 * A PendingIntent network callback was tried first: ConnectivityService
 * releases such a request ~5 s after delivering it once, so it is one-shot,
 * and re-registering while connected fires again at once.
 *
 * Jobs of an app in the NEVER/RARE standby bucket do not run, so the install
 * script puts the app on the power allowlist (EXEMPTED bucket).
 *
 * One restore window per Wi-Fi network: when a network first shows up the
 * setting is enforced for {@link #WINDOW_MS}. After that, a 0 on the same
 * network is taken as the user's choice (or an AP roam) and left alone.
 */
final class AdbWifi {
    static final String TAG = "tetherctl";

    static final int JOB_WATCH = 1;
    static final int JOB_NOW = 2;

    private static final String SETTING = "adb_wifi_enabled";
    private static final String PREFS = "adb_wifi";
    private static final String PREF_KEEP = "keep_on";
    private static final String PREF_NET = "net";          // network handle
    private static final String PREF_NET_SINCE = "net_since";
    private static final String PREF_NET_WRITES = "net_writes";

    /*
     * The system's own Wi-Fi handler writes 0 around the time the new network
     * appears, so check a few times over ~12 s and write 1 whenever it is 0.
     * At most MAX_WRITES writes per network: on a network the phone does not
     * trust, each write raises a confirmation the system then refuses.
     */
    static final long[] CHECK_AT_MS = { 1500, 3000, 5000, 8000, 12000 };
    private static final int MAX_WRITES = 3;
    private static final long WINDOW_MS = 60_000;

    private AdbWifi() {}

    static boolean keepOn(Context ctx) {
        return prefs(ctx).getBoolean(PREF_KEEP, false);
    }

    static void setKeepOn(Context ctx, boolean on) {
        prefs(ctx).edit().putBoolean(PREF_KEEP, on).commit();
    }

    /** Forget the current network, so the next run treats it as new. */
    static void forgetNetwork(Context ctx) {
        prefs(ctx).edit().remove(PREF_NET).remove(PREF_NET_SINCE)
                .remove(PREF_NET_WRITES).commit();
    }

    static boolean hasPermission(Context ctx) {
        return ctx.checkSelfPermission(Manifest.permission.WRITE_SECURE_SETTINGS)
                == PackageManager.PERMISSION_GRANTED;
    }

    /** Current value of the setting, or -1 if this app may not read it. */
    static int current(Context ctx) {
        try {
            return Settings.Global.getInt(ctx.getContentResolver(), SETTING, 0);
        } catch (SecurityException e) {
            return -1;
        }
    }

    static boolean write(Context ctx) {
        try {
            return Settings.Global.putInt(ctx.getContentResolver(), SETTING, 1);
        } catch (SecurityException e) {
            Log.w(TAG, "cannot write " + SETTING + ": " + e.getMessage());
            return false;
        }
    }

    /** Schedules the watcher, and with {@code now} a run on the next Wi-Fi. */
    static void schedule(Context ctx, boolean now) {
        JobScheduler js = js(ctx);
        js.schedule(job(ctx, JOB_WATCH)
                .addTriggerContentUri(new JobInfo.TriggerContentUri(
                        Settings.Global.getUriFor(SETTING), 0))
                .setTriggerContentUpdateDelay(500)
                .setTriggerContentMaxDelay(2000)
                .build());
        if (now) js.schedule(job(ctx, JOB_NOW).build());
        Log.i(TAG, "jobs scheduled" + (now ? " (watch + now)" : " (watch)"));
    }

    static void cancel(Context ctx) {
        js(ctx).cancel(JOB_WATCH);
        js(ctx).cancel(JOB_NOW);
        Log.i(TAG, "jobs cancelled");
    }

    static boolean watching(Context ctx) {
        return js(ctx).getPendingJob(JOB_WATCH) != null;
    }

    /** Builder for a job that needs any Wi-Fi network, internet or not. */
    private static JobInfo.Builder job(Context ctx, int id) {
        NetworkRequest wifi = new NetworkRequest.Builder()
                .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                .build();
        return new JobInfo.Builder(id, new ComponentName(ctx, AdbWifiJob.class))
                .setRequiredNetwork(wifi);
    }

    /**
     * Turns Wireless debugging back on while {@code network} is connected and
     * still inside its restore window. Runs {@code done} when finished; the
     * returned handler lets the caller cancel early.
     */
    static Handler restore(Context ctx, Network network, Runnable done) {
        final Context app = ctx.getApplicationContext();
        final Handler h = new Handler(Looper.getMainLooper());

        if (!keepOn(app) || !hasPermission(app) || network == null) {
            h.post(done);
            return h;
        }
        SharedPreferences p = prefs(app);
        long handle = network.getNetworkHandle();
        long nowMs = System.currentTimeMillis();
        if (p.getLong(PREF_NET, 0) != handle) {
            p.edit().putLong(PREF_NET, handle).putLong(PREF_NET_SINCE, nowMs)
                    .putInt(PREF_NET_WRITES, 0).commit();
            Log.i(TAG, "new Wi-Fi network " + network);
        } else if (nowMs - p.getLong(PREF_NET_SINCE, 0) > WINDOW_MS) {
            Log.i(TAG, "same network as before, past its restore window; leaving the setting alone");
            h.post(done);
            return h;
        }

        final boolean[] stopped = { false };
        for (long at : CHECK_AT_MS) {
            h.postDelayed(() -> {
                if (stopped[0]) return;
                if (!keepOn(app) || !connected(app, network)) {
                    stopped[0] = true;
                    return;
                }
                int now = current(app);
                if (now == 1) return;
                int writes = prefs(app).getInt(PREF_NET_WRITES, 0);
                if (writes >= MAX_WRITES) {
                    Log.i(TAG, "still off after " + MAX_WRITES
                            + " writes; is this network approved for Wireless debugging?");
                    stopped[0] = true;
                    return;
                }
                prefs(app).edit().putInt(PREF_NET_WRITES, writes + 1).commit();
                boolean ok = write(app);
                Log.i(TAG, "Wireless debugging was " + (now < 0 ? "unknown" : "off")
                        + "; wrote 1 (" + (ok ? "ok" : "failed") + ")");
                if (!ok) stopped[0] = true;
            }, at);
        }
        h.postDelayed(done, CHECK_AT_MS[CHECK_AT_MS.length - 1] + 200);
        return h;
    }

    private static boolean connected(Context ctx, Network network) {
        NetworkCapabilities caps = ctx.getSystemService(ConnectivityManager.class)
                .getNetworkCapabilities(network);
        return caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI);
    }

    private static JobScheduler js(Context ctx) {
        return ctx.getSystemService(JobScheduler.class);
    }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }
}

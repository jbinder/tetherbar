package dev.devj.tetherctl;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.concurrent.Executor;

/**
 * Receives {@code dev.devj.tetherctl.SET} with extras {@code channel=wifi|usb}
 * and {@code state=on|off}, and forwards the request to TetheringManager.
 *
 * The outcome is returned through the broadcast result so that
 * {@code am broadcast} prints it: result code 1 = accepted, 2 = failed, with a
 * human-readable message in the result data.
 *
 * TetheringManager is @SystemApi, so it is reached via reflection. That needs
 * the hidden-API restriction relaxed once from adb:
 * {@code settings put global hidden_api_policy 1}.
 */
public class TetherReceiver extends BroadcastReceiver {
    private static final int TETHERING_WIFI = 0;
    private static final int TETHERING_USB = 1;
    private static final long CALLBACK_TIMEOUT_MS = 8000;

    private static final int OK = 1;
    private static final int FAIL = 2;

    @Override
    public void onReceive(Context ctx, Intent intent) {
        String channel = intent.getStringExtra("channel");
        String state = intent.getStringExtra("state");
        int type = "usb".equals(channel) ? TETHERING_USB
                 : "wifi".equals(channel) ? TETHERING_WIFI : -1;
        boolean on = "on".equals(state);

        if (type < 0 || (!on && !"off".equals(state))) {
            setResultCode(FAIL);
            setResultData("usage: --es channel wifi|usb --es state on|off");
            return;
        }

        final PendingResult pr = goAsync();
        try {
            Object tm = ctx.getSystemService("tethering");
            if (tm == null) {
                throw new IllegalStateException("TetheringManager unavailable");
            }
            if (on) {
                start(tm, type, pr);
            } else {
                tm.getClass().getMethod("stopTethering", int.class).invoke(tm, type);
                finish(pr, OK, "stop requested");
            }
        } catch (Throwable t) {
            Throwable cause = t instanceof InvocationTargetException && t.getCause() != null
                    ? t.getCause() : t;
            finish(pr, FAIL, "error: " + cause);
        }
    }

    private void start(Object tm, int type, final PendingResult pr) throws Exception {
        Class<?> reqCls = Class.forName("android.net.TetheringManager$TetheringRequest");
        Class<?> builderCls = Class.forName("android.net.TetheringManager$TetheringRequest$Builder");
        Class<?> cbCls = Class.forName("android.net.TetheringManager$StartTetheringCallback");

        Object builder = builderCls.getConstructor(int.class).newInstance(type);
        Object request = builderCls.getMethod("build").invoke(builder);

        final Handler main = new Handler(Looper.getMainLooper());
        final boolean[] done = { false };

        Object callback = Proxy.newProxyInstance(cbCls.getClassLoader(), new Class<?>[] { cbCls },
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("toString".equals(name)) return "TetherReceiver.callback";
                    if ("hashCode".equals(name)) return 0;
                    if ("equals".equals(name)) return proxy == args[0];
                    if (done[0]) return null;
                    if ("onTetheringStarted".equals(name)) {
                        done[0] = true;
                        finish(pr, OK, "started");
                    } else if ("onTetheringFailed".equals(name)) {
                        done[0] = true;
                        int code = args != null && args.length > 0 && args[0] instanceof Integer
                                ? (Integer) args[0] : -1;
                        finish(pr, FAIL, "failed: " + describe(code));
                    }
                    return null;
                });

        Executor executor = main::post;
        Method startTethering = tm.getClass().getMethod("startTethering", reqCls, Executor.class, cbCls);
        startTethering.invoke(tm, request, executor, callback);

        main.postDelayed(() -> {
            if (!done[0]) {
                done[0] = true;
                finish(pr, FAIL, "timeout: no callback from TetheringManager");
            }
        }, CALLBACK_TIMEOUT_MS);
    }

    private static void finish(PendingResult pr, int code, String msg) {
        pr.setResultCode(code);
        pr.setResultData(msg);
        pr.finish();
    }

    /** TetheringManager.TETHER_ERROR_* constants, spelled out for the tray tooltip. */
    private static String describe(int code) {
        switch (code) {
            case 0:  return "no error";
            case 1:  return "unknown interface";
            case 2:  return "tethering service unavailable";
            case 3:  return "tethering unsupported on this device";
            case 4:  return "interface unavailable";
            case 5:  return "internal error";
            case 6:  return "could not tether interface (Wi-Fi may still be switching; retry)";
            case 7:  return "could not untether interface";
            case 8:  return "enable forwarding failed";
            case 9:  return "disable forwarding failed";
            case 10: return "interface configuration failed";
            case 11: return "carrier entitlement/provisioning failed";
            case 12: return "dhcp server error";
            case 13: return "entitlement check pending";
            case 14: return "no change-tethering permission (WRITE_SETTINGS not granted)";
            case 15: return "no access-tethering permission";
            case 16: return "unknown tethering type";
            case 17: return "duplicate request";
            default: return "error code " + code;
        }
    }
}

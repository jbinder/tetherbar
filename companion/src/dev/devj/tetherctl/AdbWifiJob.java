package dev.devj.tetherctl;

import android.app.job.JobParameters;
import android.app.job.JobService;
import android.os.Handler;
import android.util.Log;

/** Runs {@link AdbWifi#restore} when Wi-Fi is up. See {@link AdbWifi}. */
public class AdbWifiJob extends JobService {
    private Handler running;

    @Override
    public boolean onStartJob(JobParameters params) {
        Log.i(AdbWifi.TAG, "job " + params.getJobId() + " on " + params.getNetwork());
        running = AdbWifi.restore(this, params.getNetwork(), () -> {
            running = null;
            jobFinished(params, false);
            rewatch(params);
        });
        return true;
    }

    @Override
    public boolean onStopJob(JobParameters params) {
        if (running != null) running.removeCallbacksAndMessages(null);
        running = null;
        rewatch(params);
        return false;
    }

    /**
     * Content-trigger jobs fire once. Reschedule only after this run is over:
     * scheduling a job id while it is running stops that run.
     */
    private void rewatch(JobParameters params) {
        if (params.getJobId() == AdbWifi.JOB_WATCH && AdbWifi.keepOn(this)) {
            new Handler(getMainLooper()).post(() -> AdbWifi.schedule(this, false));
        }
    }
}

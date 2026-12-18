package org.dmcrecomp.port;

import android.app.Activity;
import android.app.Application;
import android.os.Build;
import android.os.Environment;
import android.util.Log;
import java.io.File;
import java.io.IOException;

/** Captures this app process' Java and native Logcat output to Download/dmc. */
public final class DmcLoggingApplication extends Application implements Application.ActivityLifecycleCallbacks {
  private static final String TAG = "DmcLogFile";
  private Process logcatProcess;
  private String activePath;

  @Override public void onCreate() {
    super.onCreate();
    registerActivityLifecycleCallbacks(this);
    startFileLogging();
  }

  private synchronized void startFileLogging() {
    boolean canWritePublic = Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager();
    File dir;
    if (canWritePublic) {
      dir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "dmc");
    } else {
      dir = new File(getFilesDir(), "dmc");
    }
    if (!dir.exists() && !dir.mkdirs()) { Log.e(TAG, "Cannot create log directory: " + dir); return; }
    File log = new File(dir, "dmc-logcat.txt");
    if (logcatProcess != null && logcatProcess.isAlive()) {
      if (log.getAbsolutePath().equals(activePath)) return;
      logcatProcess.destroy();
      logcatProcess = null;
    }
    try {
      File previous = new File(dir, "dmc-logcat-previous.txt");
      if (previous.exists() && !previous.delete()) Log.w(TAG, "Could not remove previous log");
      if (log.exists() && !log.renameTo(previous)) Log.w(TAG, "Could not rotate previous log");
      String pid = Integer.toString(android.os.Process.myPid());
      logcatProcess = new ProcessBuilder("logcat", "-v", "threadtime", "--pid=" + pid, "-f", log.getAbsolutePath()).redirectErrorStream(true).start();
      activePath = log.getAbsolutePath();
      Log.i(TAG, "Logcat capture started: " + activePath + " Android=" + Build.VERSION.RELEASE + " pid=" + pid);
    } catch (IOException e) { Log.e(TAG, "Failed to start Logcat file capture", e); }
  }

  @Override public void onActivityResumed(Activity activity) { startFileLogging(); }
  @Override public void onActivityCreated(Activity a, android.os.Bundle b) { }
  @Override public void onActivityStarted(Activity a) { }
  @Override public void onActivityPaused(Activity a) { }
  @Override public void onActivityStopped(Activity a) { }
  @Override public void onActivitySaveInstanceState(Activity a, android.os.Bundle b) { }
  @Override public void onActivityDestroyed(Activity a) { }
  @Override public void onTerminate() { if (logcatProcess != null) logcatProcess.destroy(); super.onTerminate(); }
}

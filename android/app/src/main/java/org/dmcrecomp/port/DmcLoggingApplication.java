package org.dmcrecomp.port;

import android.app.Application;
import android.os.Build;
import android.os.Environment;
import android.util.Log;
import java.io.File;
import java.io.IOException;

/** Captures this process' Java and native Logcat output into Download/dmc. */
public final class DmcLoggingApplication extends Application {
  private static final String TAG = "DmcLogFile";
  private Process logcatProcess;
  @Override public void onCreate() { super.onCreate(); startFileLogging(); }
  private synchronized void startFileLogging() {
    if (logcatProcess != null && logcatProcess.isAlive()) return;
    File dir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "dmc");
    if (!dir.exists() && !dir.mkdirs()) dir = new File(getExternalFilesDir(null), "dmc");
    if (dir == null || (!dir.exists() && !dir.mkdirs())) dir = new File(getFilesDir(), "dmc");
    if (dir == null || (!dir.exists() && !dir.mkdirs())) { Log.e(TAG, "Cannot create log directory"); return; }
    File log = new File(dir, "dmc-logcat.txt");
    try {
      File old = new File(dir, "dmc-logcat-previous.txt");
      if (old.exists()) old.delete();
      if (log.exists() && !log.renameTo(old)) Log.w(TAG, "Could not rotate previous log");
      String pid = Integer.toString(android.os.Process.myPid());
      logcatProcess = new ProcessBuilder("logcat", "-v", "threadtime", "--pid=" + pid, "-f", log.getAbsolutePath()).redirectErrorStream(true).start();
      Log.i(TAG, "Logcat capture started: " + log.getAbsolutePath() + " Android=" + Build.VERSION.RELEASE + " pid=" + pid);
    } catch (IOException e) { Log.e(TAG, "Could not start Logcat capture", e); }
  }
  @Override public void onTerminate() { if (logcatProcess != null) logcatProcess.destroy(); super.onTerminate(); }
}

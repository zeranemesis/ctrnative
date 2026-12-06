package fr.portnatif.ctrnative;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInstaller;
import android.os.Build;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;

// The published APK's update (android.cpp calls chercher from the menu): the newest release of zeranemesis/ctrnative
// on GitHub, when its tag comes after this build's, has its APK downloaded and installed by Android's PackageInstaller,
// which asks the player to confirm. The games stay: their modules and files are in the app's folders, not the APK.
public final class Maj {
  private static final String RELEASES = "https://api.github.com/repos/zeranemesis/ctrnative/releases?per_page=10";
  private static final String TAG = "ctrnative";

  public static void chercher(final Activity activity, final String version) {
    new Thread(new Runnable() {
      @Override public void run() {
        try {
          mettreAJour(activity, version);
        } catch (Throwable t) {
          Log.w(TAG, "maj : " + t);
        }
      }
    }, "maj").start();
  }

  private static void mettreAJour(Activity activity, String version) throws Exception {
    JSONArray releases = new JSONArray(new String(lire(RELEASES), "UTF-8"));
    JSONObject last = null;
    for (int i = 0; i < releases.length() && last == null; ++i)
      if (!releases.getJSONObject(i).optBoolean("draft")) last = releases.getJSONObject(i);
    // shortcut: tags compared as text (vAAAA.MM.JJ, then .2, .3...), wrong from a tenth release on one day
    if (last == null || last.getString("tag_name").compareTo(version) <= 0) return;
    JSONObject apk = null;
    JSONArray assets = last.getJSONArray("assets");
    for (int i = 0; i < assets.length(); ++i)
      if (assets.getJSONObject(i).getString("name").endsWith(".apk")) apk = assets.getJSONObject(i);
    if (apk == null) return;
    Log.i(TAG, "maj : " + version + " -> " + last.getString("tag_name"));
    File file = new File(activity.getCacheDir(), "maj.apk");
    String sha = telecharger(apk.getString("browser_download_url"), file);
    if (file.length() != apk.getLong("size")) throw new IOException("APK incomplet");
    String digest = apk.optString("digest", "");
    if (digest.startsWith("sha256:") && !digest.substring(7).equalsIgnoreCase(sha)) throw new IOException("APK altere");
    installer(activity, file);
  }

  private static HttpURLConnection ouvrir(String url) throws IOException {
    HttpURLConnection connection = (HttpURLConnection) new URL(url).openConnection();
    connection.setRequestProperty("User-Agent", "ctrnative-maj");
    connection.setConnectTimeout(20000);
    connection.setReadTimeout(60000);
    return connection;
  }

  private static byte[] lire(String url) throws IOException {
    HttpURLConnection connection = ouvrir(url);
    try (InputStream in = connection.getInputStream(); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
      byte[] buffer = new byte[16384];
      for (int n; (n = in.read(buffer)) > 0;) out.write(buffer, 0, n);
      return out.toByteArray();
    } finally {
      connection.disconnect();
    }
  }

  // the file and its SHA-256 (hex)
  private static String telecharger(String url, File file) throws Exception {
    MessageDigest sha = MessageDigest.getInstance("SHA-256");
    HttpURLConnection connection = ouvrir(url);
    try (InputStream in = connection.getInputStream(); OutputStream out = new FileOutputStream(file)) {
      byte[] buffer = new byte[65536];
      for (int n; (n = in.read(buffer)) > 0;) {
        out.write(buffer, 0, n);
        sha.update(buffer, 0, n);
      }
    } finally {
      connection.disconnect();
    }
    StringBuilder hex = new StringBuilder();
    for (byte b : sha.digest()) hex.append(String.format("%02x", b));
    return hex.toString();
  }

  private static void installer(Activity activity, File file) throws IOException {
    final Context context = activity.getApplicationContext();
    PackageInstaller packages = context.getPackageManager().getPackageInstaller();
    PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
    params.setAppPackageName(context.getPackageName());
    int id = packages.createSession(params);
    try (PackageInstaller.Session session = packages.openSession(id)) {
      try (OutputStream out = session.openWrite("maj.apk", 0, file.length()); InputStream in = new FileInputStream(file)) {
        byte[] buffer = new byte[65536];
        for (int n; (n = in.read(buffer)) > 0;) out.write(buffer, 0, n);
        session.fsync(out);
      }
      // Android tells the result here: the confirmation it needs from the player first, shown at once
      String action = context.getPackageName() + ".MAJ";
      BroadcastReceiver result = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent intent) {
          int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
          if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null) c.startActivity(confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
          } else {
            Log.i(TAG, "maj : installation " + status + " " + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
          }
        }
      };
      if (Build.VERSION.SDK_INT >= 33) context.registerReceiver(result, new IntentFilter(action), Context.RECEIVER_NOT_EXPORTED);
      else context.registerReceiver(result, new IntentFilter(action));
      Intent back = new Intent(action).setPackage(context.getPackageName());
      PendingIntent pending = PendingIntent.getBroadcast(context, id, back,
                                                         PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
      session.commit(pending.getIntentSender());
    }
  }
}

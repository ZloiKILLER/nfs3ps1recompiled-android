package dev.nfs3ps1.port;

import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.os.Build;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.math.BigDecimal;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.KeyStore;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.util.Collections;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;

import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManagerFactory;

/**
 * The launcher's own updates, from the project's releases on GitHub. The same as in nfs3recompiled, and for Android 6 to 7.1 too.
 *
 * <p>Once a day at most, or when the player asks, github.com/.../releases/latest is asked: it answers with the address of the latest release's
 * page, which ends in its tag. A release is newer when its tag, "v0.02", is a larger number than this build's versionName. Only then, or when
 * that page does not answer, GitHub's API is asked for the notes and the file: it allows 60 requests an hour to all who share one address, at
 * times a whole mobile network.
 *
 * <p>The release's .apk is downloaded into the cache and checked (this package, signed by this app's key, a larger version code, the size GitHub
 * gave) before Android's installer gets it. The player confirms there, and Android asks once for leave to install. Images and saves stay.
 *
 * <p>So the releases have to go on as they are: a tag "vX.YY", no pre-release, one .apk called nfs3ps1-release-X.YY.apk, the same key, the
 * version code growing.
 */
final class AppUpdater
{
    static final String REPOSITORY = "ZloiKILLER/nfs3ps1recompiled-android";
    private static final String TAG = "AppUpdater";
    private static final String RELEASES = "https://github.com/" + REPOSITORY + "/releases/";
    private static final String LATEST = "https://api.github.com/repos/" + REPOSITORY + "/releases/latest";
    /** How long an answer counts before GitHub is asked again. */
    private static final long CHECK_INTERVAL_MS = 24L * 60 * 60 * 1000;
    private static final int TIMEOUT_MS = 15000;

    /** What the checks keep: when GitHub last answered, and the API's last answer. In a file of its own: they write from their thread, and the
     * settings' file would lose what the game changed in it meanwhile. */
    private static final String STATE_FILE = "launcher_updates", CHECKED_AT = "checked_at", RELEASE = "release";

    /** A release newer than this build. */
    static final class Release
    {
        final String version, notes, apkName, apkUrl;
        final long apkSize;         // -1: not known

        Release(String version, String notes, String apkName, String apkUrl, long apkSize)
        {
            this.version = version;
            this.notes = notes;
            this.apkName = apkName;
            this.apkUrl = apkUrl;
            this.apkSize = apkSize;
        }
    }

    interface Progress
    {
        /** Bytes so far of `total`; called from the downloading thread. */
        void onProgress(long done, long total);
    }

    private AppUpdater() {}

    private static SharedPreferences state(Context context)
    {
        return context.getSharedPreferences(STATE_FILE, Context.MODE_PRIVATE);
    }

    static String installedVersion(Context context)
    {
        try
        {
            String name = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).versionName;
            return name != null ? name : "";
        }
        catch (PackageManager.NameNotFoundException e)
        {
            return "";
        }
    }

    /** Whether the check at the launcher's start is due: switched on, and the last answer older than a day. */
    static boolean checkDue(Context context)
    {
        if (!GamePreferences.get(context).getBoolean(GamePreferences.UPDATE_CHECK, true))
            return false;
        long last = state(context).getLong(CHECKED_AT, 0), now = System.currentTimeMillis();
        return now < last || now - last >= CHECK_INTERVAL_MS;
    }

    /** The newer release of the last answer, without asking GitHub; null for none. */
    static Release known(Context context)
    {
        String body = state(context).getString(RELEASE, "");
        try
        {
            return body.isEmpty() ? null : newer(context, body);
        }
        catch (JSONException e)
        {
            return null;
        }
    }

    /** Asks GitHub: the newer release, or null when this build is the latest. Runs on the calling thread. */
    static Release check(Context context) throws IOException
    {
        SharedPreferences state = state(context);
        String tag = null;
        try
        {
            tag = latestTag(context);
        }
        catch (IOException e)
        {
            Log.w(TAG, "GitHub's page of releases did not answer", e);
        }
        if (tag != null)
        {
            String version = versionOf(tag);
            if (!isNewer(version, installedVersion(context)))
            {
                // The kept answer goes too: a newer release in it was taken back since.
                state.edit().remove(RELEASE).putLong(CHECKED_AT, System.currentTimeMillis()).apply();
                return null;
            }
            Release kept = known(context);
            if (kept != null && kept.version.equals(version))
            {
                state.edit().putLong(CHECKED_AT, System.currentTimeMillis()).apply();
                return kept;
            }
        }
        try
        {
            String body = askApi(context);
            Release release = newer(context, body);
            state.edit().putString(RELEASE, body).putLong(CHECKED_AT, System.currentTimeMillis()).apply();
            return release;
        }
        catch (IOException | JSONException e)
        {
            if (tag == null)
                throw e instanceof IOException ? (IOException) e : new IOException("GitHub's answer could not be read", e);
            // The tag is enough to download by. Not kept: the next start asks the API again, for the notes.
            Log.w(TAG, "GitHub's API did not describe " + tag, e);
            String apk = "nfs3ps1-release-" + versionOf(tag) + ".apk";
            return new Release(versionOf(tag), "", apk, RELEASES + "download/" + tag + "/" + apk, -1);
        }
    }

    /** The latest release's tag, "v0.02", or null if GitHub's page does not lead to one. */
    private static String latestTag(Context context) throws IOException
    {
        HttpURLConnection connection = open(context, RELEASES + "latest");
        connection.setInstanceFollowRedirects(false);
        try
        {
            connection.getResponseCode();
            return tagIn(connection.getHeaderField("Location"));
        }
        finally
        {
            connection.disconnect();
        }
    }

    /** The tag that the address of a release's page ends in, or null if it is no such address or the tag no version. */
    static String tagIn(String address)
    {
        String page = RELEASES + "tag/";
        if (address == null || !address.regionMatches(true, 0, page, 0, page.length()))
            return null;
        String tag = address.substring(page.length());
        return versionOf(tag).matches("[0-9.]+") && number(versionOf(tag)) != null ? tag : null;
    }

    private static String versionOf(String tag)
    {
        return tag.replaceFirst("^[vV]", "");
    }

    static boolean isNewer(String theirs, String ours)
    {
        BigDecimal a = number(theirs), b = number(ours);
        return a != null && b != null && a.compareTo(b) > 0;
    }

    /** "0.02" as a number, or null when it is not one. */
    private static BigDecimal number(String version)
    {
        try
        {
            return new BigDecimal(version.trim());
        }
        catch (NumberFormatException e)
        {
            return null;
        }
    }

    private static String askApi(Context context) throws IOException
    {
        HttpURLConnection connection = open(context, LATEST);
        connection.setRequestProperty("Accept", "application/vnd.github+json");
        try
        {
            int code = connection.getResponseCode();
            if (code != HttpURLConnection.HTTP_OK)
                throw new IOException("GitHub: " + code);
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            try (InputStream in = connection.getInputStream())
            {
                byte[] buffer = new byte[16 * 1024];
                for (int n; (n = in.read(buffer)) >= 0;)
                    all.write(buffer, 0, n);
            }
            return new String(all.toByteArray(), StandardCharsets.UTF_8);
        }
        finally
        {
            connection.disconnect();
        }
    }

    /** The release in GitHub's answer if it is newer than this build and has an APK; null otherwise. */
    private static Release newer(Context context, String body) throws JSONException
    {
        JSONObject release = new JSONObject(body);
        if (release.optBoolean("draft") || release.optBoolean("prerelease"))
            return null;
        String version = versionOf(release.optString("tag_name", ""));
        JSONArray assets = release.optJSONArray("assets");
        if (!isNewer(version, installedVersion(context)) || assets == null)
            return null;
        for (int i = 0; i < assets.length(); ++i)
        {
            JSONObject asset = assets.getJSONObject(i);
            String name = asset.optString("name", "");
            if (name.toLowerCase(Locale.ROOT).endsWith(".apk"))
                return new Release(version, release.optString("body", "").trim(), name, asset.getString("browser_download_url"), asset.optLong("size", -1));
        }
        return null;
    }

    /** The release's notes with the markdown taken off: the launcher shows them as plain text. */
    static String plainNotes(String notes)
    {
        StringBuilder out = new StringBuilder();
        for (String line : notes.replace("\r", "").split("\n"))
            out.append(line.replaceFirst("^\\s*#+\\s*", "").replace("**", "").replace("__", "").replace("`", "").replaceFirst("^(\\s*)[-*]\\s+", "$1\u2022 "))
                .append('\n');
        return out.toString().trim();
    }

    private static File folder(Context context)
    {
        return new File(context.getCacheDir(), "updates");
    }

    /** What download() left behind, gone. */
    static void clearDownloads(Context context)
    {
        File[] files = folder(context).listFiles();
        if (files != null)
            for (File file : files)
                if (!file.delete())
                    Log.w(TAG, "Could not delete " + file);
    }

    /** Downloads the release's APK into the cache, whole or not at all. Interrupting the thread cancels it. */
    static File download(Context context, Release release, Progress progress) throws IOException
    {
        File folder = folder(context);
        clearDownloads(context);
        if (!folder.isDirectory() && !folder.mkdirs())
            throw new IOException("Could not create " + folder);
        // A name of its own: a download cancelled just before may still be running, and deletes its file as it ends.
        File part = File.createTempFile("update", ".part", folder);
        File apk = new File(folder, release.apkName.replaceAll("[^A-Za-z0-9._-]", "_"));
        HttpURLConnection connection = open(context, release.apkUrl);
        try
        {
            int code = connection.getResponseCode();
            if (code != HttpURLConnection.HTTP_OK)
            {
                forgetAnswer(context);
                throw new IOException("GitHub: " + code);
            }
            long total = release.apkSize > 0 ? release.apkSize : connection.getContentLength();     // the one for longer files asks for Android 7
            long done = 0;
            try (InputStream in = connection.getInputStream(); OutputStream out = new FileOutputStream(part))
            {
                byte[] buffer = new byte[64 * 1024];
                long told = 0;
                for (int n; (n = in.read(buffer)) >= 0;)
                {
                    if (Thread.currentThread().isInterrupted())
                        throw new InterruptedIOException("Cancelled");
                    out.write(buffer, 0, n);
                    done += n;
                    if (done - told >= 256 * 1024)
                    {
                        progress.onProgress(done, total);
                        told = done;
                    }
                }
            }
            if (total > 0 && done != total)
            {
                forgetAnswer(context);
                throw new IOException(done + " / " + total);
            }
            if (!part.renameTo(apk))
                throw new IOException("Could not keep " + apk);
            progress.onProgress(done, done);
            return apk;
        }
        finally
        {
            connection.disconnect();
            if (part.exists() && !part.delete())
                part.deleteOnExit();
        }
    }

    /** The release's file may have been put there anew since the API's answer: the next start asks again. */
    private static void forgetAnswer(Context context)
    {
        state(context).edit().clear().apply();
    }

    /** Refuses an APK that is not this app's update: another package, another key, an older or the same version. */
    @SuppressWarnings("deprecation")
    static void verify(Context context, File apk) throws IOException
    {
        PackageManager manager = context.getPackageManager();
        // Android 9 to 12 and the first 13 read an APK file's certificates only when GET_SIGNATURES is asked for. Without it signingInfo comes
        // back null, and a good update would be refused as signed by another key.
        int flags = PackageManager.GET_SIGNATURES;
        if (Build.VERSION.SDK_INT >= 28)
            flags |= PackageManager.GET_SIGNING_CERTIFICATES;
        String wrong = context.getString(R.string.update_wrong_file);
        PackageInfo theirs = manager.getPackageArchiveInfo(apk.getPath(), flags), ours;
        try
        {
            ours = manager.getPackageInfo(context.getPackageName(), flags);
        }
        catch (PackageManager.NameNotFoundException e)
        {
            throw new IOException(wrong, e);
        }
        if (theirs == null)
            throw new IOException(wrong);
        if (!context.getPackageName().equals(theirs.packageName))
            throw new IOException(wrong + " (" + theirs.packageName + ")");
        if (versionCode(theirs) <= versionCode(ours))
            throw new IOException(wrong + " (" + theirs.versionName + ")");
        Set<String> keys = signers(theirs);
        if (keys.isEmpty() || !keys.equals(signers(ours)))
            throw new IOException(wrong + " (signature)");
    }

    @SuppressWarnings("deprecation")
    private static long versionCode(PackageInfo info)
    {
        return Build.VERSION.SDK_INT >= 28 ? info.getLongVersionCode() : info.versionCode;
    }

    /** The SHA-256 of each certificate that signed the package. */
    @SuppressWarnings("deprecation")
    private static Set<String> signers(PackageInfo info) throws IOException
    {
        Signature[] signatures = Build.VERSION.SDK_INT >= 28 && info.signingInfo != null ? info.signingInfo.getApkContentsSigners() : info.signatures;
        Set<String> all = new HashSet<>();
        try
        {
            if (signatures != null)
                for (Signature signature : signatures)
                    all.add(new java.math.BigInteger(1, MessageDigest.getInstance("SHA-256").digest(signature.toByteArray())).toString(16));
        }
        catch (NoSuchAlgorithmException e)
        {
            throw new IOException(e);
        }
        return all;
    }

    /** Whether Android lets the launcher install. Before Android 8 there was one switch for all apps, which the installer itself asks about. */
    static boolean mayInstall(Context context)
    {
        return Build.VERSION.SDK_INT < 26 || context.getPackageManager().canRequestPackageInstalls();
    }

    /** Hands the APK to Android's installer. The answer, the window to show or why it failed, comes to UpdateInstallReceiver. Copies the whole
     * file, so not for the main thread; interrupting the thread cancels it. */
    static void install(Context context, File apk) throws IOException
    {
        PackageInstaller installer = context.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(context.getPackageName());
        params.setSize(apk.length());
        int id = -1;
        try
        {
            id = installer.createSession(params);
            try (PackageInstaller.Session session = installer.openSession(id))
            {
                try (InputStream in = new FileInputStream(apk); OutputStream out = session.openWrite("update.apk", 0, apk.length()))
                {
                    byte[] buffer = new byte[64 * 1024];
                    for (int n; (n = in.read(buffer)) >= 0;)
                        out.write(buffer, 0, n);
                    session.fsync(out);
                }
                if (Thread.currentThread().isInterrupted())
                    throw new InterruptedIOException("Cancelled");
                int flags = PendingIntent.FLAG_UPDATE_CURRENT;
                if (Build.VERSION.SDK_INT >= 31)
                    flags |= PendingIntent.FLAG_MUTABLE;        // the installer puts its status into it, and Android 12 wants this said
                session.commit(PendingIntent.getBroadcast(context, id, new Intent(context, UpdateInstallReceiver.class), flags).getIntentSender());
            }
        }
        catch (IOException | RuntimeException e)
        {
            try
            {
                if (id >= 0)
                    installer.abandonSession(id);
            }
            catch (RuntimeException gone)
            {
                e.addSuppressed(gone);
            }
            throw e;
        }
    }

    private static HttpURLConnection open(Context context, String address) throws IOException
    {
        HttpURLConnection connection = (HttpURLConnection) new URL(address).openConnection();
        if (Build.VERSION.SDK_INT < 25 && connection instanceof HttpsURLConnection)
        {
            // A redirect to GitHub's files stays with this factory.
            try (InputStream roots = context.getResources().openRawResource(R.raw.github_roots))
            {
                KeyStore system = KeyStore.getInstance("AndroidCAStore");
                system.load(null, null);
                ((HttpsURLConnection) connection).setSSLSocketFactory(trusting(system, roots));
            }
            catch (GeneralSecurityException e)
            {
                throw new IOException(e);
            }
        }
        connection.setConnectTimeout(TIMEOUT_MS);
        connection.setReadTimeout(TIMEOUT_MS);
        connection.setInstanceFollowRedirects(true);
        connection.setRequestProperty("User-Agent", "nfs3ps1-launcher");
        return connection;
    }

    /** Android 6 and 7.0 do not know who vouches for the host of GitHub's files (Let's Encrypt, ISRG Root X1): that root is trusted beside the
     * system's own. */
    static SSLSocketFactory trusting(KeyStore system, InputStream roots) throws GeneralSecurityException, IOException
    {
        KeyStore all = KeyStore.getInstance(KeyStore.getDefaultType());
        all.load(null, null);
        for (String name : Collections.list(system.aliases()))
            if (system.isCertificateEntry(name))
                all.setCertificateEntry(name, system.getCertificate(name));
        int count = 0;
        for (Certificate root : CertificateFactory.getInstance("X.509").generateCertificates(roots))
            all.setCertificateEntry("github" + count++, root);
        TrustManagerFactory trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init(all);
        SSLContext tls = SSLContext.getInstance("TLS");
        tls.init(null, trust.getTrustManagers(), null);
        return tls.getSocketFactory();
    }
}

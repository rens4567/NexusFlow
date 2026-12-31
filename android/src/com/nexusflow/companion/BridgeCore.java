package com.nexusflow.companion;

import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.DhcpInfo;
import android.net.Uri;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.MediaStore;
import android.provider.OpenableColumns;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicLong;

import android.content.ComponentName;
import android.provider.Settings;

public final class BridgeCore {
    public interface StatusListener {
        void onStatusChanged();
    }

    public interface PowerCallback {
        void onResult(boolean ok, String message);
    }

    public interface RemoteActionHandler {
        void onReply(String replyId, String text);
        void onMarkRead(String replyId);
    }

    private static final String PREFS_NAME = "nexusflow_bridge_prefs";
    private static final String KEY_CODE = "pair_code";
    private static final String KEY_TOKEN = "pair_token";
    private static final String KEY_PC_IP = "pc_ip";
    private static final String KEY_PC_PORT = "pc_port";
    private static final String KEY_PC_NAME = "pc_name";
    private static final String KEY_PC_MACS = "pc_macs";
    private static final String KEY_PC_BCASTS = "pc_bcasts";
    private static final String KEY_FILTER_ENABLED = "notif_filter_enabled";
    private static final String KEY_ALLOWED_PKGS = "notif_allowed_pkgs";
    private static final String KEY_THEME_ID = "app_theme_id";
    private static final String KEY_AUTO_CLIP = "auto_clip_pc";

    private static final class PendingUpload {
        final String id;
        final Uri uri;
        final String fileName;
        final long size;
        PendingUpload(String id, Uri uri, String fileName, long size) {
            this.id = id;
            this.uri = uri;
            this.fileName = fileName;
            this.size = size;
        }
    }

    private static final Map<String, PendingUpload> sPendingUploads = new HashMap<>();
    private static final AtomicLong sXferSeq = new AtomicLong(1);
    private static volatile String sLastPcText = "";
    private static volatile String sTransferStatus = "Готов к обмену текстом и файлами без сжатия";
    private static volatile Uri sLastReceivedFileUri = null;
    private static volatile String sLastReceivedFileName = "";
    private static volatile String sLastClipSent = "";

    public static final int PHONE_UDP_PORT = 47891;
    public static final int PC_UDP_PORT = 47892;

    private static final CopyOnWriteArrayList<StatusListener> sListeners = new CopyOnWriteArrayList<>();
    private static final Object sQueueLock = new Object();
    private static final ArrayDeque<String> sOutQueue = new ArrayDeque<>(64);
    private static final Handler sMainHandler = new Handler(Looper.getMainLooper());
    private static final SecureRandom sRng = new SecureRandom();

    private static volatile boolean sWorkersRunning = false;
    private static volatile boolean sConnected = false;
    private static volatile String sStatusText = "Ожидание ПК в одной сети Wi-Fi";
    private static volatile Socket sActiveSocket = null;
    private static volatile long sLastReconnectWakeMs = 0L;
    private static volatile int sLastNotifAccess = -1;
    private static volatile RemoteActionHandler sRemoteActionHandler = null;

    public static void setRemoteActionHandler(RemoteActionHandler h) {
        sRemoteActionHandler = h;
    }

    private BridgeCore() {}

    public static void addListener(StatusListener l) {
        if (l != null && !sListeners.contains(l)) sListeners.add(l);
    }

    public static void removeListener(StatusListener l) {
        sListeners.remove(l);
    }

    private static void notifyListeners() {
        sMainHandler.post(() -> {
            for (StatusListener l : sListeners) {
                try { l.onStatusChanged(); } catch (Throwable ignored) {}
            }
        });
    }

    public static String getOrCreatePairCode(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String code = sp.getString(KEY_CODE, "");
        if (code == null || code.length() != 6) {
            code = generateCode6();
            sp.edit().putString(KEY_CODE, code).apply();
        }
        return code;
    }

    public static String regeneratePairCode(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String code = generateCode6();
        sp.edit()
            .putString(KEY_CODE, code)
            .remove(KEY_TOKEN)
            .remove(KEY_PC_IP)
            .remove(KEY_PC_PORT)
            .remove(KEY_PC_NAME)
            .remove(KEY_PC_MACS)
            .remove(KEY_PC_BCASTS)
            .apply();
        sConnected = false;
        sStatusText = "Ожидание ПК в одной сети Wi-Fi";
        closeActiveSocket();
        notifyListeners();
        return code;
    }

    private static String generateCode6() {
        int val = 100000 + sRng.nextInt(900000);
        return String.valueOf(val);
    }

    public static boolean isPaired(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String tok = sp.getString(KEY_TOKEN, "");
        String ip = sp.getString(KEY_PC_IP, "");
        return tok != null && !tok.isEmpty() && ip != null && !ip.isEmpty();
    }

    public static boolean isConnected() {
        return sConnected;
    }

    public static String getPairedPcName(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return sp.getString(KEY_PC_NAME, "");
    }

    public static String getSavedPrimaryMac(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String macs = sp.getString(KEY_PC_MACS, "");
        if (macs == null || macs.isEmpty()) return "";
        int comma = macs.indexOf(',');
        return comma > 0 ? macs.substring(0, comma).trim() : macs.trim();
    }

    public static boolean hasSavedMac(Context ctx) {
        return !getSavedPrimaryMac(ctx).isEmpty();
    }

    public static boolean isAppFilterEnabled(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return sp.getBoolean(KEY_FILTER_ENABLED, false);
    }

    public static void setAppFilterEnabled(Context ctx, boolean enabled) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        sp.edit().putBoolean(KEY_FILTER_ENABLED, enabled).apply();
    }

    public static Set<String> getAllowedPackages(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> raw = sp.getStringSet(KEY_ALLOWED_PKGS, null);
        return raw == null ? new HashSet<>() : new HashSet<>(raw);
    }

    public static void setAllowedPackages(Context ctx, Set<String> pkgs) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        sp.edit().putStringSet(KEY_ALLOWED_PKGS, new HashSet<>(pkgs)).apply();
    }

    public static int getThemeId(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return sp.getInt(KEY_THEME_ID, 1);
    }

    public static void setThemeId(Context ctx, int themeId) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        sp.edit().putInt(KEY_THEME_ID, themeId).apply();
    }

    public static boolean isAutoClipEnabled(Context ctx) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return sp.getBoolean(KEY_AUTO_CLIP, false);
    }

    public static void setAutoClipEnabled(Context ctx, boolean enabled) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        sp.edit().putBoolean(KEY_AUTO_CLIP, enabled).apply();
    }

    public static String getLastPcText() { return sLastPcText; }
    public static String getLastTransferStatus() { return sTransferStatus; }
    public static Uri getLastReceivedFileUri() { return sLastReceivedFileUri; }
    public static String getLastReceivedFileName() { return sLastReceivedFileName; }

    public static void copyToClipboard(Context ctx, String text) {
        if (text == null || text.isEmpty()) return;
        sMainHandler.post(() -> {
            try {
                ClipboardManager cm = (ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) {
                    sLastClipSent = text;
                    cm.setPrimaryClip(ClipData.newPlainText("NexusFlow", text));
                }
            } catch (Throwable ignored) {}
        });
    }

    public static void checkAutoClipboardToPc(Context ctx) {
        if (!isAutoClipEnabled(ctx) || !isPaired(ctx)) return;
        try {
            ClipboardManager cm = (ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm == null || !cm.hasPrimaryClip()) return;
            ClipData clip = cm.getPrimaryClip();
            if (clip == null || clip.getItemCount() == 0) return;
            CharSequence cs = clip.getItemAt(0).coerceToText(ctx);
            if (cs == null) return;
            String txt = cs.toString();
            if (txt.isEmpty() || txt.equals(sLastClipSent) || txt.equals(sLastPcText)) return;
            sLastClipSent = txt;
            sendTextToPc(ctx, txt, null);
        } catch (Throwable ignored) {}
    }

    public static void sendTextToPc(Context ctx, String text, PowerCallback cb) {
        if (text == null || text.isEmpty()) {
            if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Пустой текст"));
            return;
        }
        if (!isPaired(ctx)) {
            if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Сначала привяжите ПК по коду"));
            return;
        }
        final Context appCtx = ctx.getApplicationContext();
        sLastClipSent = text;
        new Thread(() -> {
            SharedPreferences sp = appCtx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String pcIp = sp.getString(KEY_PC_IP, "");
            int pcPort = sp.getInt(KEY_PC_PORT, 47890);
            String token = sp.getString(KEY_TOKEN, "");
            if (pcIp.isEmpty() || token.isEmpty()) {
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, "ПК не привязан"));
                return;
            }
            byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
            sTransferStatus = "Отправка текста (" + text.length() + " симв.)…";
            notifyListeners();
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress(pcIp, pcPort), 3500);
                s.setTcpNoDelay(true);
                s.setSendBufferSize(524288);
                s.setSoTimeout(30000);
                OutputStream os = new BufferedOutputStream(s.getOutputStream(), 65536);
                String hdr = "XFER_PUT|" + token + "|TEXT|" + bytes.length + "|1|Текст с телефона\n";
                os.write(hdr.getBytes(StandardCharsets.UTF_8));
                int off = 0;
                while (off < bytes.length) {
                    int chunk = Math.min(bytes.length - off, 65536);
                    os.write(bytes, off, chunk);
                    off += chunk;
                }
                os.flush();
                BufferedReader br = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                String resp = br.readLine();
                boolean ok = resp != null && resp.startsWith("XFER_OK");
                sTransferStatus = ok
                    ? ("Текст отправлен на Остров ПК (" + text.length() + " симв.) ✓")
                    : "Ошибка отправки текста";
                notifyListeners();
                if (cb != null) sMainHandler.post(() -> cb.onResult(ok, sTransferStatus));
            } catch (Throwable t) {
                sTransferStatus = "ПК недоступен в Wi-Fi";
                notifyListeners();
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, sTransferStatus));
            }
        }, "NF-PutText").start();
    }

    private static String sanitizeFileName(String raw) {
        if (raw == null || raw.trim().isEmpty()) return "file_from_phone.bin";
        String clean = raw.replaceAll("[\\\\/:*?\"<>|\\r\\n]", "_").trim();
        while (clean.startsWith(".")) clean = clean.substring(1);
        return clean.isEmpty() ? "file_from_phone.bin" : clean;
    }

    private static String formatBytes(long bytes) {
        if (bytes < 1024L) return bytes + " Б";
        if (bytes < 1024L * 1024L) return String.format(Locale.US, "%.1f КБ", bytes / 1024.0);
        if (bytes < 1024L * 1024L * 1024L) return String.format(Locale.US, "%.1f МБ", bytes / 1048576.0);
        return String.format(Locale.US, "%.2f ГБ", bytes / 1073741824.0);
    }

    public static void offerFileToPc(Context ctx, Uri uri, PowerCallback cb) {
        if (uri == null) return;
        if (!isPaired(ctx)) {
            if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Сначала привяжите ПК"));
            return;
        }
        final Context appCtx = ctx.getApplicationContext();
        new Thread(() -> {
            String name = "file.bin";
            long size = -1L;
            try (Cursor c = appCtx.getContentResolver().query(uri, null, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    int ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                    int si = c.getColumnIndex(OpenableColumns.SIZE);
                    if (ni >= 0 && c.getString(ni) != null) name = c.getString(ni);
                    if (si >= 0 && !c.isNull(si)) size = c.getLong(si);
                }
            } catch (Throwable ignored) {}
            name = sanitizeFileName(name);
            if (size < 0) {
                try (InputStream is = appCtx.getContentResolver().openInputStream(uri)) {
                    if (is != null) {
                        byte[] tmp = new byte[65536];
                        long sum = 0;
                        int r;
                        while ((r = is.read(tmp)) > 0) sum += r;
                        size = sum;
                    }
                } catch (Throwable ignored) {}
            }
            if (size < 0) {
                sTransferStatus = "Не удалось открыть файл";
                notifyListeners();
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, sTransferStatus));
                return;
            }
            String xid = "af_" + sXferSeq.getAndIncrement() + "_" + System.currentTimeMillis();
            PendingUpload up = new PendingUpload(xid, uri, name, size);
            synchronized (sPendingUploads) {
                sPendingUploads.put(xid, up);
            }
            enqueueRawLine("XFER_OFFER|" + xid + "|" + size + "|" + name);
            sTransferStatus = "Ожидание приёма на ПК: " + name + " (" + formatBytes(size) + ")";
            notifyListeners();
            if (cb != null) sMainHandler.post(() -> cb.onResult(true, sTransferStatus));
        }, "NF-OfferFile").start();
    }

    private static void startUploadWorker(Context ctx, PendingUpload up) {
        final Context appCtx = ctx.getApplicationContext();
        new Thread(() -> {
            SharedPreferences sp = appCtx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String pcIp = sp.getString(KEY_PC_IP, "");
            int pcPort = sp.getInt(KEY_PC_PORT, 47890);
            String token = sp.getString(KEY_TOKEN, "");
            if (pcIp.isEmpty() || token.isEmpty()) return;

            long t0 = System.currentTimeMillis();
            long sent = 0L;
            try (Socket s = new Socket();
                 InputStream in = appCtx.getContentResolver().openInputStream(up.uri)) {
                if (in == null) throw new java.io.IOException("openInputStream null");
                s.connect(new InetSocketAddress(pcIp, pcPort), 4000);
                s.setTcpNoDelay(true);
                s.setSendBufferSize(1048576);
                s.setSoTimeout(30000);

                OutputStream out = new BufferedOutputStream(s.getOutputStream(), 262144);
                String hdr = "XFER_PUT|" + token + "|FILE|" + up.size + "|" + up.id + "|" + up.fileName + "\n";
                out.write(hdr.getBytes(StandardCharsets.UTF_8));

                byte[] buf = new byte[262144]; // 256 KB wire-speed raw stream (zero compression)
                long lastUi = t0;
                int r;
                while (sent < up.size && (r = in.read(buf, 0, (int) Math.min(buf.length, up.size - sent))) > 0) {
                    out.write(buf, 0, r);
                    sent += r;
                    long now = System.currentTimeMillis();
                    if (now - lastUi >= 200L) {
                        lastUi = now;
                        int pct = up.size > 0 ? (int) ((sent * 100L) / up.size) : 100;
                        double sec = Math.max(0.001, (now - t0) / 1000.0);
                        sTransferStatus = String.format(Locale.US, "Отправка %s: %d%% (%.1f МБ/с)",
                            up.fileName, pct, (sent / 1048576.0) / sec);
                        notifyListeners();
                    }
                }
                out.flush();
                BufferedReader br = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                String resp = br.readLine();
                boolean ok = (sent == up.size) && resp != null && resp.startsWith("XFER_OK");
                double sec = Math.max(0.001, (System.currentTimeMillis() - t0) / 1000.0);
                sTransferStatus = ok
                    ? String.format(Locale.US, "Отправлен: %s (%s · %.1f МБ/с) ✓",
                        up.fileName, formatBytes(sent), (sent / 1048576.0) / sec)
                    : ("Ошибка передачи: " + up.fileName);
            } catch (Throwable t) {
                sTransferStatus = "Ошибка отправки: " + up.fileName;
            }
            notifyListeners();
        }, "NF-PutFile").start();
    }

    private static void startDownloadFromPc(Context ctx, String xid, String kind, long expectedSize, String rawName) {
        final Context appCtx = ctx.getApplicationContext();
        final String safeName = sanitizeFileName(rawName);
        new Thread(() -> {
            SharedPreferences sp = appCtx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String pcIp = sp.getString(KEY_PC_IP, "");
            int pcPort = sp.getInt(KEY_PC_PORT, 47890);
            String token = sp.getString(KEY_TOKEN, "");
            if (pcIp.isEmpty() || token.isEmpty()) return;

            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress(pcIp, pcPort), 4000);
                s.setTcpNoDelay(true);
                s.setReceiveBufferSize(1048576);
                s.setSoTimeout(30000);

                OutputStream os = s.getOutputStream();
                os.write(("XFER_GET|" + token + "|" + xid + "\n").getBytes(StandardCharsets.UTF_8));
                os.flush();

                InputStream rawIn = new BufferedInputStream(s.getInputStream(), 262144);
                ByteArrayOutputStream hdrBuf = new ByteArrayOutputStream();
                int ch;
                while ((ch = rawIn.read()) != -1) {
                    if (ch == '\n') break;
                    hdrBuf.write(ch);
                    if (hdrBuf.size() > 512) break;
                }
                String hdrLine = hdrBuf.toString(StandardCharsets.UTF_8.name()).trim();
                if (!hdrLine.startsWith("OK|")) return;
                long byteLen = parseIntLong(hdrLine.substring(3), expectedSize);

                if ("TEXT".equals(kind)) {
                    ByteArrayOutputStream txtOut = new ByteArrayOutputStream((int) Math.min(byteLen, 1048576L));
                    byte[] buf = new byte[65536];
                    long got = 0;
                    while (got < byteLen) {
                        int want = (int) Math.min(buf.length, byteLen - got);
                        int r = rawIn.read(buf, 0, want);
                        if (r <= 0) break;
                        txtOut.write(buf, 0, r);
                        got += r;
                    }
                    String text = new String(txtOut.toByteArray(), StandardCharsets.UTF_8);
                    sLastPcText = text;
                    sTransferStatus = "Получен текст с ПК (" + text.length() + " симв.) ✓";
                    copyToClipboard(appCtx, text);
                    postLocalNotify(appCtx, "Текст с ПК (" + text.length() + " симв.)", text, null);
                    notifyListeners();
                    return;
                }

                // FILE: save raw uncompressed bytes to Downloads/NexusFlow
                long t0 = System.currentTimeMillis();
                long got = 0;
                Uri savedUri = null;
                if (Build.VERSION.SDK_INT >= 29) {
                    ContentValues cv = new ContentValues();
                    cv.put(MediaStore.Downloads.DISPLAY_NAME, safeName);
                    cv.put(MediaStore.Downloads.MIME_TYPE, "application/octet-stream");
                    cv.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/NexusFlow");
                    cv.put(MediaStore.Downloads.IS_PENDING, 1);
                    ContentResolver cr = appCtx.getContentResolver();
                    savedUri = cr.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, cv);
                    if (savedUri != null) {
                        try (OutputStream fout = cr.openOutputStream(savedUri)) {
                            if (fout == null) throw new java.io.IOException("openOutputStream null");
                            byte[] buf = new byte[262144];
                            long lastUi = t0;
                            while (got < byteLen) {
                                int want = (int) Math.min(buf.length, byteLen - got);
                                int r = rawIn.read(buf, 0, want);
                                if (r <= 0) break;
                                fout.write(buf, 0, r);
                                got += r;
                                long now = System.currentTimeMillis();
                                if (now - lastUi >= 200L) {
                                    lastUi = now;
                                    int pct = byteLen > 0 ? (int) ((got * 100L) / byteLen) : 100;
                                    double sec = Math.max(0.001, (now - t0) / 1000.0);
                                    sTransferStatus = String.format(Locale.US, "Приём %s: %d%% (%.1f МБ/с)",
                                        safeName, pct, (got / 1048576.0) / sec);
                                    notifyListeners();
                                }
                            }
                            fout.flush();
                        }
                        ContentValues doneCv = new ContentValues();
                        doneCv.put(MediaStore.Downloads.IS_PENDING, 0);
                        cr.update(savedUri, doneCv, null, null);
                    }
                } else {
                    File dir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "NexusFlow");
                    if (!dir.exists()) dir.mkdirs();
                    File outFile = new File(dir, safeName);
                    try (FileOutputStream fout = new FileOutputStream(outFile)) {
                        byte[] buf = new byte[262144];
                        while (got < byteLen) {
                            int want = (int) Math.min(buf.length, byteLen - got);
                            int r = rawIn.read(buf, 0, want);
                            if (r <= 0) break;
                            fout.write(buf, 0, r);
                            got += r;
                        }
                        fout.flush();
                    }
                    savedUri = Uri.fromFile(outFile);
                }
                double sec = Math.max(0.001, (System.currentTimeMillis() - t0) / 1000.0);
                boolean ok = (got == byteLen && savedUri != null);
                if (ok) {
                    sLastReceivedFileUri = savedUri;
                    sLastReceivedFileName = safeName;
                    sTransferStatus = String.format(Locale.US, "Принят с ПК: %s (%s · %.1f МБ/с) ✓",
                        safeName, formatBytes(got), (got / 1048576.0) / sec);
                    postLocalNotify(appCtx, "Файл с ПК принят без сжатия", safeName + " (" + formatBytes(got) + ")", savedUri);
                } else {
                    sTransferStatus = "Ошибка приёма файла: " + safeName;
                }
                notifyListeners();
            } catch (Throwable t) {
                sTransferStatus = "Ошибка загрузки с ПК";
                notifyListeners();
            }
        }, "NF-GetXfer").start();
    }

    private static long parseIntLong(String s, long def) {
        try { return Long.parseLong(s.trim()); } catch (Throwable ignored) { return def; }
    }

    private static void postLocalNotify(Context ctx, String title, String body, Uri fileUri) {
        try {
            NotificationManager nm = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            String chId = "nexusflow_xfer";
            if (Build.VERSION.SDK_INT >= 26) {
                NotificationChannel ch = new NotificationChannel(chId, "Передача с ПК", NotificationManager.IMPORTANCE_HIGH);
                nm.createNotificationChannel(ch);
            }
            Intent clickIntent = (fileUri != null)
                ? new Intent(Intent.ACTION_VIEW).setData(fileUri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK)
                : new Intent(ctx, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 23 ? PendingIntent.FLAG_IMMUTABLE : 0);
            PendingIntent pi = PendingIntent.getActivity(ctx, (int) (System.currentTimeMillis() & 0x7FFF), clickIntent, flags);
            android.app.Notification.Builder nb = (Build.VERSION.SDK_INT >= 26)
                ? new android.app.Notification.Builder(ctx, chId)
                : new android.app.Notification.Builder(ctx);
            nb.setSmallIcon(R.drawable.ic_nexus_notif)
              .setContentTitle(title)
              .setContentText(body.length() > 140 ? body.substring(0, 140) + "…" : body)
              .setAutoCancel(true)
              .setContentIntent(pi);
            nm.notify((int) (System.currentTimeMillis() & 0x7FFFFFFF), nb.build());
        } catch (Throwable ignored) {}
    }

    public static boolean isPackageAllowed(Context ctx, String pkg) {
        if (!isAppFilterEnabled(ctx)) return true;
        if (pkg == null || pkg.isEmpty()) return false;
        return getAllowedPackages(ctx).contains(pkg);
    }

    public static void sendPowerCommand(Context ctx, String cmd, PowerCallback cb) {
        if (!isPaired(ctx)) {
            if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Сначала привяжите ПК по 6-значному коду"));
            return;
        }
        Context appCtx = ctx.getApplicationContext();
        new Thread(() -> {
            SharedPreferences sp = appCtx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String pcIp = sp.getString(KEY_PC_IP, "");
            int pcPort = sp.getInt(KEY_PC_PORT, 47890);
            String token = sp.getString(KEY_TOKEN, "");
            if (pcIp.isEmpty() || token.isEmpty()) {
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Нет данных подключённого ПК"));
                return;
            }
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress(pcIp, pcPort), 2500);
                s.setSoTimeout(2500);
                BufferedWriter w = new BufferedWriter(new OutputStreamWriter(s.getOutputStream(), StandardCharsets.UTF_8));
                BufferedReader r = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                String devName = (Build.MANUFACTURER + " " + Build.MODEL).replace('|', ' ').trim();
                w.write("HELLO|" + token + "|" + devName + "|1.0\nCMD|" + cmd + "\n");
                w.flush();
                String line;
                boolean acked = false;
                String replyMsg = "Команда отправлена ✓";
                while ((line = r.readLine()) != null) {
                    if (line.startsWith("CMD_ACK|")) {
                        acked = true;
                        break;
                    } else if (line.startsWith("CMD_ERR|DISABLED")) {
                        replyMsg = "Выкл. управление питанием в настройках ПК";
                        break;
                    }
                }
                final boolean ok = acked;
                final String msg = replyMsg;
                if (cb != null) sMainHandler.post(() -> cb.onResult(ok, msg));
            } catch (Throwable t) {
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, "ПК недоступен в сети Wi-Fi"));
            }
        }, "NF-PowerCmd").start();
    }

    public static void sendWakeOnLan(Context ctx, PowerCallback cb) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String macsCsv = sp.getString(KEY_PC_MACS, "");
        String bcastsCsv = sp.getString(KEY_PC_BCASTS, "");
        if (macsCsv == null || macsCsv.trim().isEmpty()) {
            if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Сначала привяжите ПК (чтобы сохранить MAC-адрес)"));
            return;
        }
        Context appCtx = ctx.getApplicationContext();
        new Thread(() -> {
            try {
                List<byte[]> macBytesList = new ArrayList<>();
                for (String raw : macsCsv.split(",")) {
                    byte[] mb = parseMac(raw.trim());
                    if (mb != null) macBytesList.add(mb);
                }
                if (macBytesList.isEmpty()) {
                    if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Неверный MAC-адрес ПК"));
                    return;
                }

                Set<String> targets = new LinkedHashSet<>();
                targets.add("255.255.255.255");
                if (bcastsCsv != null) {
                    for (String b : bcastsCsv.split(",")) {
                        String trimmed = b.trim();
                        if (!trimmed.isEmpty()) targets.add(trimmed);
                    }
                }
                try {
                    WifiManager wm = (WifiManager) appCtx.getSystemService(Context.WIFI_SERVICE);
                    if (wm != null) {
                        DhcpInfo dhcp = wm.getDhcpInfo();
                        if (dhcp != null && dhcp.ipAddress != 0 && dhcp.netmask != 0) {
                            int bcast = (dhcp.ipAddress & dhcp.netmask) | (~dhcp.netmask);
                            byte[] quads = new byte[]{
                                (byte) (bcast & 0xFF),
                                (byte) ((bcast >> 8) & 0xFF),
                                (byte) ((bcast >> 16) & 0xFF),
                                (byte) ((bcast >> 24) & 0xFF)
                            };
                            targets.add(InetAddress.getByAddress(quads).getHostAddress());
                        }
                    }
                } catch (Throwable ignored) {}

                try (DatagramSocket sock = new DatagramSocket()) {
                    sock.setBroadcast(true);
                    int[] ports = new int[]{9, 7};
                    for (int burst = 0; burst < 3; burst++) {
                        for (byte[] macBytes : macBytesList) {
                            byte[] pkt = new byte[102];
                            for (int i = 0; i < 6; i++) pkt[i] = (byte) 0xFF;
                            for (int i = 6; i < 102; i += 6) {
                                System.arraycopy(macBytes, 0, pkt, i, 6);
                            }
                            for (String ip : targets) {
                                try {
                                    InetAddress dst = InetAddress.getByName(ip);
                                    for (int port : ports) {
                                        sock.send(new DatagramPacket(pkt, pkt.length, dst, port));
                                    }
                                } catch (Throwable ignored) {}
                            }
                        }
                        if (burst < 2) Thread.sleep(45);
                    }
                }
                String firstMac = getSavedPrimaryMac(appCtx);
                if (cb != null) sMainHandler.post(() -> cb.onResult(true, "Сигнал включения отправлен (" + firstMac + ") ✓"));
            } catch (Throwable t) {
                if (cb != null) sMainHandler.post(() -> cb.onResult(false, "Ошибка отправки Wake-on-LAN"));
            }
        }, "NF-WoL").start();
    }

    private static byte[] parseMac(String s) {
        if (s == null) return null;
        String[] hex = s.split("[:-]");
        if (hex.length != 6) return null;
        byte[] out = new byte[6];
        try {
            for (int i = 0; i < 6; i++) out[i] = (byte) Integer.parseInt(hex[i], 16);
            return out;
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static String getStatusText() {
        return sStatusText;
    }

    public static boolean isNotificationAccessEnabled(Context ctx) {
        try {
            String flat = Settings.Secure.getString(ctx.getContentResolver(), "enabled_notification_listeners");
            if (flat == null) return false;
            ComponentName cn = new ComponentName(ctx, NotificationCatcherService.class);
            return flat.contains(cn.flattenToString()) || flat.contains(ctx.getPackageName());
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static void notifyCapabilities(Context ctx, boolean enabled) {
        int val = enabled ? 1 : 0;
        if (sLastNotifAccess == val) return;
        sLastNotifAccess = val;
        enqueueRawLine("CAPS|" + val);
        notifyListeners();
    }

    private static void enqueueRawLine(String line) {
        synchronized (sQueueLock) {
            if (sOutQueue.size() >= 64) sOutQueue.pollFirst();
            sOutQueue.offerLast(line);
            sQueueLock.notifyAll();
        }
    }

    public static void enqueueNotification(Context ctx, String appName, String title, String body) {
        enqueueNotification(ctx, appName, title, body, "");
    }

    public static void enqueueNotification(Context ctx, String appName, String title, String body, String replyId) {
        if (!isPaired(ctx)) return;
        String a = cleanField(appName, 40);
        String t = cleanField(title, 80);
        String b = cleanField(body, 140);
        String rid = cleanField(replyId, 24);
        if (t.isEmpty() && b.isEmpty()) return;
        if (a.isEmpty()) a = "Телефон";
        if (t.isEmpty()) t = a;
        if (rid.isEmpty()) {
            enqueueRawLine("NOTIF|" + a + "|" + t + "|" + b);
        } else {
            enqueueRawLine("NOTIF|" + a + "|" + t + "|" + b + "|" + rid);
        }
    }

    private static String cleanField(String s, int maxLen) {
        if (s == null) return "";
        String cleaned = s.replace('|', '/').replace('\r', ' ').replace('\n', ' ').trim();
        if (cleaned.length() > maxLen) {
            return cleaned.substring(0, maxLen - 1) + "…";
        }
        return cleaned;
    }

    public static void ensureWorkersStarted(Context appCtx) {
        if (sWorkersRunning) return;
        synchronized (BridgeCore.class) {
            if (sWorkersRunning) return;
            sWorkersRunning = true;
            Thread udpThread = new Thread(() -> runUdpListener(appCtx.getApplicationContext()), "NF-Udp");
            udpThread.setDaemon(true);
            udpThread.start();

            Thread tcpThread = new Thread(() -> runTcpClientLoop(appCtx.getApplicationContext()), "NF-Tcp");
            tcpThread.setDaemon(true);
            tcpThread.start();
        }
    }

    private static void closeActiveSocket() {
        Socket s = sActiveSocket;
        sActiveSocket = null;
        if (s != null) {
            try { s.close(); } catch (Throwable ignored) {}
        }
    }

    private static void savePairing(Context ctx, String ip, int port, String pcName, String token, boolean sendWelcome) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        sp.edit()
            .putString(KEY_PC_IP, ip)
            .putInt(KEY_PC_PORT, port)
            .putString(KEY_PC_NAME, pcName)
            .putString(KEY_TOKEN, token)
            .apply();
        sStatusText = "Подключение к " + pcName + "…";
        sLastReconnectWakeMs = System.currentTimeMillis();
        if (sendWelcome) {
            enqueueRawLine("NOTIF|NexusFlow Mobile|Телефон подключён|Уведомления с телефона теперь приходят на Остров");
        }
        closeActiveSocket();
        synchronized (sQueueLock) { sQueueLock.notifyAll(); }
        notifyListeners();
    }

    private static void runUdpListener(Context ctx) {
        byte[] buf = new byte[1024];
        while (sWorkersRunning) {
            try (DatagramSocket sock = new DatagramSocket(null)) {
                sock.setReuseAddress(true);
                sock.bind(new InetSocketAddress(PHONE_UDP_PORT));
                sock.setSoTimeout(3000);
                while (sWorkersRunning) {
                    try {
                        DatagramPacket pkt = new DatagramPacket(buf, buf.length);
                        sock.receive(pkt);
                        String msg = new String(pkt.getData(), 0, pkt.getLength(), StandardCharsets.UTF_8).trim();
                        handleUdpMessage(ctx, msg);
                    } catch (java.net.SocketTimeoutException ignored) {
                    }
                }
            } catch (Throwable t) {
                try { Thread.sleep(1500); } catch (InterruptedException ignored) {}
            }
        }
    }

    private static void handleUdpMessage(Context ctx, String msg) {
        if (msg.isEmpty()) return;
        String[] parts = msg.split("\\|", -1);
        SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);

        if ("NXF_PAIR_REQ".equals(parts[0]) && parts.length >= 6) {
            String code = parts[1].trim();
            String pcIp = parts[2].trim();
            int pcPort = parseInt(parts[3], 47890);
            String pcName = parts[4].trim();
            String token = parts[5].trim();
            String myCode = getOrCreatePairCode(ctx);
            if (myCode.equals(code) && !pcIp.isEmpty() && !token.isEmpty()) {
                savePairing(ctx, pcIp, pcPort, pcName.isEmpty() ? pcIp : pcName, token, true);
            }
        } else if ("NXF_FIND".equals(parts[0]) && parts.length >= 5) {
            String tok = parts[1].trim();
            String pcIp = parts[2].trim();
            int pcPort = parseInt(parts[3], 47890);
            String pcName = parts[4].trim();
            String savedTok = sp.getString(KEY_TOKEN, "");
            if (savedTok != null && !savedTok.isEmpty() && savedTok.equals(tok) && !pcIp.isEmpty()) {
                String oldIp = sp.getString(KEY_PC_IP, "");
                if (!sConnected || !pcIp.equals(oldIp)) {
                    savePairing(ctx, pcIp, pcPort, pcName.isEmpty() ? pcIp : pcName, tok, false);
                }
            }
        }
    }

    private static void sendWhoisBroadcast(Context ctx, String token) {
        if (token == null || token.isEmpty()) return;
        try (DatagramSocket sock = new DatagramSocket()) {
            sock.setBroadcast(true);
            sock.setSoTimeout(1200);
            byte[] data = ("NXF_WHOIS|" + token).getBytes(StandardCharsets.UTF_8);
            DatagramPacket pkt = new DatagramPacket(data, data.length,
                InetAddress.getByName("255.255.255.255"), PC_UDP_PORT);
            sock.send(pkt);

            byte[] rx = new byte[512];
            DatagramPacket resp = new DatagramPacket(rx, rx.length);
            sock.receive(resp);
            String msg = new String(resp.getData(), 0, resp.getLength(), StandardCharsets.UTF_8).trim();
            String[] p = msg.split("\\|", -1);
            if ("NXF_HOST".equals(p[0]) && p.length >= 5 && token.equals(p[1].trim())) {
                String newIp = p[2].trim();
                int newPort = parseInt(p[3], 47890);
                String newName = p[4].trim();
                if (!newIp.isEmpty()) {
                    SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
                    sp.edit()
                        .putString(KEY_PC_IP, newIp)
                        .putInt(KEY_PC_PORT, newPort)
                        .putString(KEY_PC_NAME, newName.isEmpty() ? newIp : newName)
                        .apply();
                    sStatusText = "Найден ПК " + (newName.isEmpty() ? newIp : newName);
                }
            }
        } catch (Throwable ignored) {}
    }

    private static void runTcpClientLoop(Context ctx) {
        while (sWorkersRunning) {
            SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String pcIp = sp.getString(KEY_PC_IP, "");
            int pcPort = sp.getInt(KEY_PC_PORT, 47890);
            String token = sp.getString(KEY_TOKEN, "");
            String pcName = sp.getString(KEY_PC_NAME, "PC");

            if (pcIp == null || pcIp.isEmpty() || token == null || token.isEmpty()) {
                sConnected = false;
                try { Thread.sleep(800); } catch (InterruptedException ignored) {}
                continue;
            }

            Socket sock = null;
            try {
                sock = new Socket();
                sock.connect(new InetSocketAddress(pcIp, pcPort), 3000);
                sock.setTcpNoDelay(true);
                sock.setKeepAlive(true);
                sock.setSoTimeout(32000);
                sActiveSocket = sock;

                BufferedWriter writer = new BufferedWriter(
                    new OutputStreamWriter(sock.getOutputStream(), StandardCharsets.UTF_8));
                BufferedReader reader = new BufferedReader(
                    new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));

                int hasNotif = isNotificationAccessEnabled(ctx) ? 1 : 0;
                sLastNotifAccess = hasNotif;
                String devName = (Build.MANUFACTURER + " " + Build.MODEL).replace('|', ' ').trim();
                writer.write("HELLO|" + token + "|" + devName + "|1.1|" + hasNotif + "\n");
                writer.flush();

                final Socket readerSock = sock;
                final long[] lastRxHolder = new long[]{System.currentTimeMillis()};
                Thread rxThread = new Thread(() -> {
                    try {
                        String line;
                        while (sWorkersRunning && sActiveSocket == readerSock && !readerSock.isClosed()) {
                            line = reader.readLine();
                            if (line == null) break; // Immediate FIN/EOF detection!
                            lastRxHolder[0] = System.currentTimeMillis();
                            if (line.startsWith("OK|")) {
                                String[] op = line.split("\\|", -1);
                                SharedPreferences.Editor ed = sp.edit();
                                if (op.length >= 2 && !op[1].trim().isEmpty()) ed.putString(KEY_PC_NAME, op[1].trim());
                                if (op.length >= 3 && !op[2].trim().isEmpty()) ed.putString(KEY_PC_MACS, op[2].trim());
                                if (op.length >= 4 && !op[3].trim().isEmpty()) ed.putString(KEY_PC_BCASTS, op[3].trim());
                                ed.apply();
                                notifyListeners();
                            } else if (line.startsWith("REPLY|")) {
                                String[] rp = line.split("\\|", 3);
                                RemoteActionHandler h = sRemoteActionHandler;
                                if (h != null && rp.length >= 3) {
                                    h.onReply(rp[1], rp[2]);
                                }
                            } else if (line.startsWith("MARKREAD|")) {
                                String[] mp = line.split("\\|", 2);
                                RemoteActionHandler h = sRemoteActionHandler;
                                if (h != null && mp.length >= 2) {
                                    h.onMarkRead(mp[1]);
                                }
                            } else if (line.startsWith("XFER_ACCEPT|")) {
                                String xid = line.substring("XFER_ACCEPT|".length()).trim();
                                PendingUpload up;
                                synchronized (sPendingUploads) {
                                    up = sPendingUploads.remove(xid);
                                }
                                if (up != null) startUploadWorker(ctx, up);
                            } else if (line.startsWith("XFER_REJECT|")) {
                                String xid = line.substring("XFER_REJECT|".length()).trim();
                                PendingUpload up;
                                synchronized (sPendingUploads) {
                                    up = sPendingUploads.remove(xid);
                                }
                                if (up != null) {
                                    sTransferStatus = "Отклонено на ПК: " + up.fileName;
                                    notifyListeners();
                                }
                            } else if (line.startsWith("XFER_READY|")) {
                                String[] xp = line.split("\\|", 5);
                                if (xp.length >= 5) {
                                    long sz = parseIntLong(xp[3], 0L);
                                    startDownloadFromPc(ctx, xp[1].trim(), xp[2].trim(), sz, xp[4]);
                                }
                            }
                        }
                    } catch (Throwable ignored) {
                    } finally {
                        try { readerSock.close(); } catch (Throwable ignored) {}
                        synchronized (sQueueLock) { sQueueLock.notifyAll(); }
                    }
                }, "NF-TcpReader");
                rxThread.setDaemon(true);
                rxThread.start();

                sConnected = true;
                sStatusText = "Подключён к ПК: " + (pcName.isEmpty() ? pcIp : pcName);
                notifyListeners();

                long lastPingMs = System.currentTimeMillis();
                while (sWorkersRunning && sActiveSocket == sock && !sock.isClosed()) {
                    String item;
                    synchronized (sQueueLock) {
                        if (sOutQueue.isEmpty()) {
                            try { sQueueLock.wait(800); } catch (InterruptedException ignored) {}
                        }
                        item = sOutQueue.peekFirst();
                    }
                    if (!sWorkersRunning || sActiveSocket != sock || sock.isClosed()) break;

                    if (item != null) {
                        writer.write(item + "\n");
                        writer.flush();
                        synchronized (sQueueLock) {
                            if (item.equals(sOutQueue.peekFirst())) sOutQueue.pollFirst();
                        }
                        continue;
                    }

                    long now = System.currentTimeMillis();
                    if (now - lastRxHolder[0] >= 35000L) {
                        throw new java.io.IOException("Keepalive timeout");
                    }
                    if (now - lastPingMs >= 12000L) {
                        lastPingMs = now;
                        writer.write("PING\n");
                        writer.flush();
                    }
                }
            } catch (Throwable t) {
                sConnected = false;
                sStatusText = "Поиск ПК в Wi-Fi (" + pcName + ")…";
                notifyListeners();
                sendWhoisBroadcast(ctx, token);
                try { Thread.sleep(1800); } catch (InterruptedException ignored) {}
            } finally {
                sConnected = false;
                if (sock != null) {
                    try { sock.close(); } catch (Throwable ignored) {}
                }
                if (sActiveSocket == sock) sActiveSocket = null;
                notifyListeners();
            }
        }
    }

    private static int parseInt(String s, int def) {
        try { return Integer.parseInt(s.trim()); } catch (Throwable ignored) { return def; }
    }
}

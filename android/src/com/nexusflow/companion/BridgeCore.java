package com.nexusflow.companion;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.DhcpInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.InputStreamReader;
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
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArrayList;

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

package com.nexusflow.companion;

import android.app.Notification;
import android.app.PendingIntent;
import android.app.RemoteInput;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Parcelable;
import android.service.notification.NotificationListenerService;
import android.service.notification.StatusBarNotification;

import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;

public class NotificationCatcherService extends NotificationListenerService {
    private static final class CachedActions {
        PendingIntent replyIntent;
        RemoteInput[] remoteInputs;
        PendingIntent markReadIntent;
    }

    private static final Map<String, CachedActions> sActionCache = new LinkedHashMap<String, CachedActions>(20, 0.75f, false) {
        @Override
        protected boolean removeEldestEntry(Map.Entry<String, CachedActions> eldest) {
            return size() > 16;
        }
    };
    private static long sReplySeq = 0L;
    private static volatile String sLastDedupKey = "";
    private static volatile long sLastDedupMs = 0L;

    @Override
    public void onListenerConnected() {
        super.onListenerConnected();
        final Context appCtx = getApplicationContext();
        BridgeCore.setRemoteActionHandler(new BridgeCore.RemoteActionHandler() {
            @Override
            public void onReply(String replyId, String text) {
                executeRemoteReply(appCtx, replyId, text);
            }

            @Override
            public void onMarkRead(String replyId) {
                executeMarkRead(appCtx, replyId);
            }
        });
        BridgeCore.ensureWorkersStarted(appCtx);
        BridgeCore.notifyCapabilities(appCtx, true);
        WifiBridgeService.ensureStarted(appCtx);
    }

    @Override
    public void onListenerDisconnected() {
        super.onListenerDisconnected();
        BridgeCore.notifyCapabilities(getApplicationContext(), false);
    }

    @Override
    public void onNotificationPosted(StatusBarNotification sbn) {
        if (sbn == null) return;
        String pkg = sbn.getPackageName();
        if (pkg == null || getPackageName().equals(pkg)) return;
        if (!BridgeCore.isPackageAllowed(getApplicationContext(), pkg)) return;

        Notification notif = sbn.getNotification();
        if (notif == null) return;
        if ((notif.flags & Notification.FLAG_ONGOING_EVENT) != 0) return;

        Bundle extras = notif.extras;
        String title = "";
        String body = "";

        if (extras != null) {
            title = pickFirstText(
                extras.getCharSequence(Notification.EXTRA_CONVERSATION_TITLE),
                extras.getCharSequence(Notification.EXTRA_TITLE_BIG),
                extras.getCharSequence(Notification.EXTRA_TITLE)
            );

            // 1. Check MessagingStyle messages first (Telegram, WhatsApp, Discord, SMS)
            try {
                Parcelable[] msgs = extras.getParcelableArray(Notification.EXTRA_MESSAGES);
                if (msgs != null && msgs.length > 0) {
                    Parcelable lastObj = msgs[msgs.length - 1];
                    if (lastObj instanceof Bundle) {
                        Bundle mb = (Bundle) lastObj;
                        CharSequence msgText = mb.getCharSequence("text");
                        CharSequence sender = mb.getCharSequence("sender");
                        if ((sender == null || sender.length() == 0) && android.os.Build.VERSION.SDK_INT >= 28) {
                            Object spObj = mb.get("sender_person");
                            if (spObj instanceof android.app.Person) {
                                sender = ((android.app.Person) spObj).getName();
                            }
                        }
                        String msgStr = msgText != null ? msgText.toString().trim() : "";
                        String senderStr = sender != null ? sender.toString().trim() : "";
                        if (!msgStr.isEmpty()) {
                            body = (!senderStr.isEmpty() && !senderStr.equalsIgnoreCase(title))
                                ? (senderStr + ": " + msgStr)
                                : msgStr;
                        }
                    }
                }
            } catch (Throwable ignored) {}

            // 2. BigText / Text
            if (body.isEmpty()) {
                body = pickFirstText(
                    extras.getCharSequence(Notification.EXTRA_BIG_TEXT),
                    extras.getCharSequence(Notification.EXTRA_TEXT),
                    extras.getCharSequence(Notification.EXTRA_SUB_TEXT)
                );
            }

            // 3. InboxStyle text lines
            if (body.isEmpty()) {
                try {
                    CharSequence[] lines = extras.getCharSequenceArray(Notification.EXTRA_TEXT_LINES);
                    if (lines != null && lines.length > 0) {
                        StringBuilder sb = new StringBuilder();
                        int count = 0;
                        for (int i = lines.length - 1; i >= 0 && count < 2; --i) {
                            if (lines[i] == null) continue;
                            String ls = lines[i].toString().trim();
                            if (ls.isEmpty()) continue;
                            if (sb.length() > 0) sb.insert(0, " · ");
                            sb.insert(0, ls);
                            count++;
                        }
                        body = sb.toString();
                    }
                } catch (Throwable ignored) {}
            }
        }

        if (body.isEmpty() && notif.tickerText != null) {
            body = notif.tickerText.toString().trim();
        }
        if (title.isEmpty() && body.isEmpty()) return;

        // Skip bare group summaries that carry no actual message body
        if ((notif.flags & Notification.FLAG_GROUP_SUMMARY) != 0 && body.isEmpty()) return;

        long now = System.currentTimeMillis();
        String dedupKey = pkg + "\n" + title + "\n" + body;
        if (dedupKey.equals(sLastDedupKey) && (now - sLastDedupMs) < 2000L) return;
        sLastDedupKey = dedupKey;
        sLastDedupMs = now;

        String appName = pkg;
        try {
            PackageManager pm = getPackageManager();
            ApplicationInfo ai = pm.getApplicationInfo(pkg, 0);
            CharSequence lbl = pm.getApplicationLabel(ai);
            if (lbl != null && lbl.length() > 0) appName = lbl.toString();
        } catch (Throwable ignored) {}

        String replyId = "";
        try {
            if (notif.actions != null && notif.actions.length > 0) {
                CachedActions ca = new CachedActions();
                for (Notification.Action act : notif.actions) {
                    if (act == null || act.actionIntent == null) continue;
                    RemoteInput[] ris = act.getRemoteInputs();
                    if (ris != null && ris.length > 0 && ca.replyIntent == null) {
                        ca.replyIntent = act.actionIntent;
                        ca.remoteInputs = ris;
                    } else if (act.title != null && ca.markReadIntent == null) {
                        String tl = act.title.toString().toLowerCase(Locale.ROOT);
                        if (tl.contains("read") || tl.contains("прочит") || tl.contains("отмет")) {
                            ca.markReadIntent = act.actionIntent;
                        }
                    }
                }
                if (ca.replyIntent != null || ca.markReadIntent != null) {
                    synchronized (sActionCache) {
                        replyId = "r" + (++sReplySeq);
                        sActionCache.put(replyId, ca);
                    }
                }
            }
        } catch (Throwable ignored) {}

        BridgeCore.ensureWorkersStarted(getApplicationContext());
        BridgeCore.enqueueNotification(getApplicationContext(), appName, title, body, replyId);
    }

    private static void executeRemoteReply(Context ctx, String replyId, String text) {
        if (replyId == null || text == null || text.trim().isEmpty()) return;
        CachedActions ca;
        synchronized (sActionCache) {
            ca = sActionCache.get(replyId);
        }
        if (ca == null || ca.replyIntent == null || ca.remoteInputs == null || ca.remoteInputs.length == 0) return;
        try {
            Intent fill = new Intent();
            Bundle results = new Bundle();
            for (RemoteInput ri : ca.remoteInputs) {
                results.putCharSequence(ri.getResultKey(), text);
            }
            RemoteInput.addResultsToIntent(ca.remoteInputs, fill, results);
            ca.replyIntent.send(ctx, 0, fill);
        } catch (Throwable ignored) {}
    }

    private static void executeMarkRead(Context ctx, String replyId) {
        if (replyId == null) return;
        CachedActions ca;
        synchronized (sActionCache) {
            ca = sActionCache.get(replyId);
        }
        if (ca == null || ca.markReadIntent == null) return;
        try {
            ca.markReadIntent.send(ctx, 0, new Intent());
        } catch (Throwable ignored) {}
    }

    private static String pickFirstText(CharSequence... vals) {
        if (vals == null) return "";
        for (CharSequence cs : vals) {
            if (cs != null) {
                String s = cs.toString().trim();
                if (!s.isEmpty()) return s;
            }
        }
        return "";
    }
}

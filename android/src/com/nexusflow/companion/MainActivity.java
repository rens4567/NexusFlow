package com.nexusflow.companion;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsetsController;
import android.widget.ArrayAdapter;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

public class MainActivity extends Activity implements BridgeCore.StatusListener {
    private static final class ThemePalette {
        final int id;
        final String name;
        final boolean dark;
        final boolean dotStyle;
        final boolean holiday;
        final int bgTop;
        final int bgBottom;
        final int panel;
        final int panel2;
        final int row;
        final int border;
        final int text;
        final int muted;
        final int accent;
        final int accentText;
        final int glowA;
        final int glowB;

        ThemePalette(int id, String name, boolean dark, boolean dotStyle, boolean holiday,
                     int bgTop, int bgBottom, int panel, int panel2, int row, int border,
                     int text, int muted, int accent, int accentText, int glowA, int glowB) {
            this.id = id;
            this.name = name;
            this.dark = dark;
            this.dotStyle = dotStyle;
            this.holiday = holiday;
            this.bgTop = bgTop;
            this.bgBottom = bgBottom;
            this.panel = panel;
            this.panel2 = panel2;
            this.row = row;
            this.border = border;
            this.text = text;
            this.muted = muted;
            this.accent = accent;
            this.accentText = accentText;
            this.glowA = glowA;
            this.glowB = glowB;
        }
    }

    private static final ThemePalette[] PC_THEMES = new ThemePalette[] {
        new ThemePalette(1,  "Windows",   true,  false, false, 0xFF202020, 0xFF141414, 0xEB1E1E1E, 0xFF2A2A2A, 0xFF262626, 0x22FFFFFF, 0xFFF3F3F3, 0xFFA6A6A6, 0xFF0078D7, 0xFFFFFFFF, 0x2C0078D7, 0x200099BC),
        new ThemePalette(10, "Nothing",   true,  true,  false, 0xFF0C0C0F, 0xFF060608, 0xEB0E0E11, 0xFF18181C, 0xFF121216, 0x2AFFFFFF, 0xFFF6F6F8, 0xFF9898A0, 0xFFD71921, 0xFFFFFFFF, 0x28D71921, 0x16FFFFFF),
        new ThemePalette(2,  "AMOLED",    true,  false, false, 0xFF000000, 0xFF000000, 0xF20A0A0A, 0xFF101012, 0xFF0E0E10, 0x1EFFFFFF, 0xFFF7F8FA, 0xFF92949A, 0xFF00D6F0, 0xFF080C10, 0x16FFFFFF, 0x1800D6F0),
        new ThemePalette(5,  "Светлая",   false, false, false, 0xFFF9FAFC, 0xFFEBEFF5, 0xF2FFFFFF, 0xFFEBEFF6, 0xFFFFFFFF, 0x1A0F172A, 0xFF14181F, 0xFF647080, 0xFF0067C0, 0xFFFFFFFF, 0x140067C0, 0x10648CDC),
        new ThemePalette(6,  "Графит",    true,  false, false, 0xFF191A1E, 0xFF101114, 0xEC18191D, 0xFF22242A, 0xFF1C1D22, 0x18FFFFFF, 0xFFF2F3F5, 0xFF92969E, 0xFFE2E5EB, 0xFF121316, 0x12FFFFFF, 0x0EB4BAC4),
        new ThemePalette(4,  "Норд",      true,  false, false, 0xFF151A22, 0xFF0F1318, 0xEC151A22, 0xFF1E2530, 0xFF181E27, 0x18D8DEE9, 0xFFECEFF4, 0xFF8C9AAC, 0xFF88C0D0, 0xFF0F141A, 0x1888C0D0, 0x1481A1C1),
        new ThemePalette(7,  "Новый год", true,  false, true,  0xFF0F222E, 0xFF070F16, 0xEC0D1C27, 0xFF142A38, 0xFF10212D, 0x2CFAD26E, 0xFFF4F8FC, 0xFF9AB6C6, 0xFFFAC648, 0xFF121418, 0x22FAC648, 0x1C2CBC8A)
    };

    private static ThemePalette findTheme(int id) {
        for (ThemePalette t : PC_THEMES) if (t.id == id) return t;
        return PC_THEMES[0];
    }

    private ThemePalette curTheme = PC_THEMES[0];
    private Typeface dotTypeface;
    private View glowCanvas;
    private TextView brandView;
    private TextView subView;
    private TextView statusPill;
    private TextView themeLabelView;
    private TextView codeLabelView;
    private TextView codeView;
    private TextView wifiHintView;
    private TextView refreshCodeBtn;
    private TextView permTitleView;
    private TextView notifAccessText;
    private TextView notifBtn;
    private TextView appInfoBtn;
    private TextView filterSummaryText;
    private TextView filterBtn;
    private TextView testBtn;
    private TextView powerTitleView;
    private TextView powerInfoText;
    private TextView wakeBtn;
    private TextView shutdownBtn;
    private TextView sleepBtn;

    private static final int REQ_PICK_FILES = 201;
    private TextView xferTitleView;
    private TextView xferStatusView;
    private EditText xferInput;
    private TextView sendTextBtn;
    private TextView pasteSendBtn;
    private TextView pickFileBtn;
    private Switch autoClipSwitch;
    private TextView pcTextPreviewView;
    private TextView copyPcTextBtn;
    private TextView openPcFileBtn;

    private final List<LinearLayout> glassCards = new ArrayList<>();
    private LinearLayout permCardRef;
    private final List<TextView> secondaryButtons = new ArrayList<>();
    private final List<ThemeTileHolder> themeTiles = new ArrayList<>();

    private static final class ThemeTileHolder {
        final ThemePalette palette;
        final View preview;
        final TextView label;
        ThemeTileHolder(ThemePalette palette, View preview, TextView label) {
            this.palette = palette;
            this.preview = preview;
            this.label = label;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 101);
        }

        try {
            dotTypeface = getResources().getFont(R.font.ndot57);
        } catch (Throwable ignored) {
            dotTypeface = Typeface.MONOSPACE;
        }
        curTheme = findTheme(BridgeCore.getThemeId(this));

        WifiBridgeService.ensureStarted(this);
        setContentView(buildGlassUi());
        applyTheme(curTheme.id, false);
        refreshUi();
        handleIncomingShareIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIncomingShareIntent(intent);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            BridgeCore.checkAutoClipboardToPc(this);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_FILES && resultCode == RESULT_OK && data != null) {
            int count = 0;
            ClipData cd = data.getClipData();
            if (cd != null && cd.getItemCount() > 0) {
                for (int i = 0; i < cd.getItemCount(); i++) {
                    Uri u = cd.getItemAt(i).getUri();
                    if (u != null) {
                        BridgeCore.offerFileToPc(this, u, null);
                        count++;
                    }
                }
            } else if (data.getData() != null) {
                BridgeCore.offerFileToPc(this, data.getData(), null);
                count = 1;
            }
            if (count > 0) {
                Toast.makeText(this, "Отправлено предложение на ПК (" + count + " файл.) — примите в приложении ПК", Toast.LENGTH_LONG).show();
            }
        }
    }

    private void handleIncomingShareIntent(Intent intent) {
        if (intent == null) return;
        String action = intent.getAction();
        if (Intent.ACTION_SEND.equals(action)) {
            Uri stream = intent.getParcelableExtra(Intent.EXTRA_STREAM);
            if (stream != null) {
                BridgeCore.offerFileToPc(this, stream, (ok, msg) -> Toast.makeText(this, msg, Toast.LENGTH_LONG).show());
                return;
            }
            String txt = intent.getStringExtra(Intent.EXTRA_TEXT);
            if (txt != null && !txt.isEmpty()) {
                if (xferInput != null) xferInput.setText(txt);
                BridgeCore.sendTextToPc(this, txt, (ok, msg) -> Toast.makeText(this, msg, Toast.LENGTH_SHORT).show());
            }
        } else if (Intent.ACTION_SEND_MULTIPLE.equals(action)) {
            ArrayList<Uri> list = intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
            if (list != null && !list.isEmpty()) {
                for (Uri u : list) {
                    if (u != null) BridgeCore.offerFileToPc(this, u, null);
                }
                Toast.makeText(this, "Файлы (" + list.size() + ") отправлены на приём ПК", Toast.LENGTH_LONG).show();
            }
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        BridgeCore.addListener(this);
        BridgeCore.ensureWorkersStarted(getApplicationContext());
        BridgeCore.notifyCapabilities(getApplicationContext(), isNotificationServiceEnabled());
        refreshUi();
    }

    @Override
    protected void onPause() {
        BridgeCore.removeListener(this);
        super.onPause();
    }

    @Override
    public void onStatusChanged() {
        refreshUi();
    }

    private View buildGlassUi() {
        FrameLayout root = new FrameLayout(this);

        // Background gradient + soft ambient radial glows synced with selected PC theme
        glowCanvas = new View(this) {
            private final Paint pBg = new Paint();
            private final Paint pA = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pB = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pDot = new Paint(Paint.ANTI_ALIAS_FLAG);
            private int lastW = 0, lastH = 0, lastThemeId = -1;

            private void rebuildShaders(int w, int h) {
                lastW = w;
                lastH = h;
                lastThemeId = curTheme.id;
                pBg.setShader(new LinearGradient(0, 0, 0, h, curTheme.bgTop, curTheme.bgBottom, Shader.TileMode.CLAMP));
                pA.setShader(new RadialGradient(
                    w * 0.16f, h * 0.14f, Math.max(w, h) * 0.56f,
                    curTheme.glowA, Color.TRANSPARENT, Shader.TileMode.CLAMP));
                pB.setShader(new RadialGradient(
                    w * 0.86f, h * 0.84f, Math.max(w, h) * 0.54f,
                    curTheme.glowB, Color.TRANSPARENT, Shader.TileMode.CLAMP));
            }

            @Override
            protected void onSizeChanged(int w, int h, int oldw, int oldh) {
                super.onSizeChanged(w, h, oldw, oldh);
                if (w > 0 && h > 0) rebuildShaders(w, h);
            }

            @Override
            protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                int w = getWidth(), h = getHeight();
                if (w <= 0 || h <= 0) return;
                if (w != lastW || h != lastH || lastThemeId != curTheme.id) {
                    rebuildShaders(w, h);
                }
                canvas.drawPaint(pBg);
                canvas.drawPaint(pA);
                canvas.drawPaint(pB);
                if (curTheme.dotStyle) {
                    pDot.setColor(0x14FFFFFF);
                    int step = dp(18);
                    float r = dp(1);
                    for (int y = dp(24); y < h; y += step) {
                        for (int x = dp(12); x < w; x += step) {
                            canvas.drawCircle(x, y, r, pDot);
                        }
                    }
                }
            }
        };
        root.addView(glowCanvas, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        col.setPadding(pad, dp(42), pad, dp(28));

        // Header with default PC app icon + title
        LinearLayout headRow = new LinearLayout(this);
        headRow.setOrientation(LinearLayout.HORIZONTAL);
        headRow.setGravity(Gravity.CENTER_VERTICAL);

        ImageView iconView = new ImageView(this);
        iconView.setImageResource(R.mipmap.ic_launcher);
        LinearLayout.LayoutParams icoLp = new LinearLayout.LayoutParams(dp(44), dp(44));
        icoLp.rightMargin = dp(12);
        headRow.addView(iconView, icoLp);

        LinearLayout titleCol = new LinearLayout(this);
        titleCol.setOrientation(LinearLayout.VERTICAL);
        brandView = new TextView(this);
        brandView.setText("NEXUSFLOW // MOBILE");
        brandView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 19);
        titleCol.addView(brandView);

        subView = new TextView(this);
        subView.setText("Уведомления с телефона на Динамический остров ПК");
        subView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        subView.setPadding(0, dp(2), 0, 0);
        titleCol.addView(subView);
        headRow.addView(titleCol, new LinearLayout.LayoutParams(
            0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f));
        col.addView(headRow);

        statusPill = new TextView(this);
        statusPill.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        statusPill.setPadding(dp(14), dp(8), dp(14), dp(8));
        LinearLayout.LayoutParams pillLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        pillLp.topMargin = dp(14);
        pillLp.bottomMargin = dp(16);
        col.addView(statusPill, pillLp);

        // Card 0: Theme Switcher matching PC NexusUI
        LinearLayout themeCard = makeGlassCard();
        themeLabelView = new TextView(this);
        themeLabelView.setText("ТЕМА ОФОРМЛЕНИЯ");
        themeLabelView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        themeLabelView.setLetterSpacing(0.08f);
        themeLabelView.setPadding(0, 0, 0, dp(10));
        themeCard.addView(themeLabelView);

        HorizontalScrollView themeScroll = new HorizontalScrollView(this);
        themeScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout themeRow = new LinearLayout(this);
        themeRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < PC_THEMES.length; i++) {
            final ThemePalette tp = PC_THEMES[i];
            LinearLayout tile = new LinearLayout(this);
            tile.setOrientation(LinearLayout.VERTICAL);
            tile.setGravity(Gravity.CENTER_HORIZONTAL);
            LinearLayout.LayoutParams tLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            if (i > 0) tLp.leftMargin = dp(10);

            View preview = makeThemePreviewView(tp);
            tile.addView(preview, new LinearLayout.LayoutParams(dp(92), dp(52)));

            TextView lbl = new TextView(this);
            lbl.setText(tp.name);
            lbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            lbl.setGravity(Gravity.CENTER);
            lbl.setPadding(0, dp(5), 0, 0);
            tile.addView(lbl);

            tile.setOnClickListener(v -> applyTheme(tp.id, true));
            themeTiles.add(new ThemeTileHolder(tp, preview, lbl));
            themeRow.addView(tile, tLp);
        }
        themeScroll.addView(themeRow);
        themeCard.addView(themeScroll);
        col.addView(themeCard, cardLp());

        // Card 1: Connection Code
        LinearLayout codeCard = makeGlassCard();
        codeLabelView = new TextView(this);
        codeLabelView.setText("КОД ПОДКЛЮЧЕНИЯ");
        codeLabelView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        codeLabelView.setLetterSpacing(0.08f);
        codeCard.addView(codeLabelView);

        codeView = new TextView(this);
        codeView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 44);
        codeView.setGravity(Gravity.CENTER);
        codeView.setPadding(0, dp(14), 0, dp(14));
        codeView.setLetterSpacing(0.14f);
        codeCard.addView(codeView);

        wifiHintView = new TextView(this);
        wifiHintView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        wifiHintView.setGravity(Gravity.CENTER);
        wifiHintView.setPadding(0, 0, 0, dp(14));
        codeCard.addView(wifiHintView);

        refreshCodeBtn = makeSecondaryButton("Обновить код");
        refreshCodeBtn.setOnClickListener(v -> {
            BridgeCore.regeneratePairCode(this);
            refreshUi();
        });
        codeCard.addView(refreshCodeBtn);
        col.addView(codeCard, cardLp());

        // Card 1B: Fast Text & Uncompressed File Transfer (Phone <-> PC)
        LinearLayout xferCard = makeGlassCard();
        xferTitleView = new TextView(this);
        xferTitleView.setText("Обмен с ПК · текст и файлы без сжатия");
        xferTitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        xferTitleView.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        xferCard.addView(xferTitleView);

        autoClipSwitch = new Switch(this);
        autoClipSwitch.setText("Авто-отправка буфера обмена при открытии");
        autoClipSwitch.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        autoClipSwitch.setChecked(BridgeCore.isAutoClipEnabled(this));
        autoClipSwitch.setPadding(0, dp(8), 0, dp(8));
        autoClipSwitch.setOnCheckedChangeListener((btn, isChecked) -> BridgeCore.setAutoClipEnabled(this, isChecked));
        xferCard.addView(autoClipSwitch);

        xferInput = new EditText(this);
        xferInput.setHint("Вставьте или введите большой текст для Острова ПК…");
        xferInput.setMinLines(2);
        xferInput.setMaxLines(5);
        xferInput.setGravity(Gravity.TOP | Gravity.START);
        xferInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        xferInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        xferInput.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams xiLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        xiLp.bottomMargin = dp(8);
        xferCard.addView(xferInput, xiLp);

        LinearLayout txtBtnRow = new LinearLayout(this);
        txtBtnRow.setOrientation(LinearLayout.HORIZONTAL);
        sendTextBtn = makePrimaryButton("Отправить текст");
        sendTextBtn.setOnClickListener(v -> {
            String t = xferInput.getText() == null ? "" : xferInput.getText().toString();
            if (t.trim().isEmpty()) {
                Toast.makeText(this, "Введите текст или нажмите «Буфер → ПК»", Toast.LENGTH_SHORT).show();
                return;
            }
            BridgeCore.sendTextToPc(this, t, (ok, msg) -> Toast.makeText(this, msg, Toast.LENGTH_SHORT).show());
        });
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        stLp.rightMargin = dp(6);
        txtBtnRow.addView(sendTextBtn, stLp);

        pasteSendBtn = makeSecondaryButton("Буфер → ПК");
        pasteSendBtn.setOnClickListener(v -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            String clipTxt = null;
            if (cm != null && cm.hasPrimaryClip() && cm.getPrimaryClip() != null && cm.getPrimaryClip().getItemCount() > 0) {
                CharSequence cs = cm.getPrimaryClip().getItemAt(0).coerceToText(this);
                if (cs != null) clipTxt = cs.toString();
            }
            if (clipTxt == null || clipTxt.isEmpty()) {
                Toast.makeText(this, "Буфер обмена телефона пуст", Toast.LENGTH_SHORT).show();
                return;
            }
            xferInput.setText(clipTxt);
            BridgeCore.sendTextToPc(this, clipTxt, (ok, msg) -> Toast.makeText(this, msg, Toast.LENGTH_SHORT).show());
        });
        LinearLayout.LayoutParams psLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        psLp.leftMargin = dp(6);
        txtBtnRow.addView(pasteSendBtn, psLp);
        xferCard.addView(txtBtnRow);

        pickFileBtn = makeSecondaryButton("Выбрать файл для отправки на ПК (без сжатия)");
        LinearLayout.LayoutParams pfLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        pfLp.topMargin = dp(8);
        pickFileBtn.setOnClickListener(v -> {
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            pick.addCategory(Intent.CATEGORY_OPENABLE);
            pick.setType("*/*");
            pick.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            startActivityForResult(pick, REQ_PICK_FILES);
        });
        xferCard.addView(pickFileBtn, pfLp);

        xferStatusView = new TextView(this);
        xferStatusView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        xferStatusView.setPadding(0, dp(10), 0, dp(6));
        xferCard.addView(xferStatusView);

        pcTextPreviewView = new TextView(this);
        pcTextPreviewView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        pcTextPreviewView.setPadding(0, dp(4), 0, dp(8));
        xferCard.addView(pcTextPreviewView);

        LinearLayout rxBtnRow = new LinearLayout(this);
        rxBtnRow.setOrientation(LinearLayout.HORIZONTAL);
        copyPcTextBtn = makeSecondaryButton("Копировать с ПК");
        copyPcTextBtn.setOnClickListener(v -> {
            String t = BridgeCore.getLastPcText();
            if (t == null || t.isEmpty()) {
                Toast.makeText(this, "Пока нет текста с ПК", Toast.LENGTH_SHORT).show();
                return;
            }
            BridgeCore.copyToClipboard(this, t);
            Toast.makeText(this, "Скопировано (" + t.length() + " симв.) ✓", Toast.LENGTH_SHORT).show();
        });
        LinearLayout.LayoutParams cpLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        cpLp.rightMargin = dp(6);
        rxBtnRow.addView(copyPcTextBtn, cpLp);

        openPcFileBtn = makeSecondaryButton("Открыть файл");
        openPcFileBtn.setOnClickListener(v -> {
            Uri u = BridgeCore.getLastReceivedFileUri();
            if (u == null) {
                Toast.makeText(this, "Пока нет принятых файлов с ПК", Toast.LENGTH_SHORT).show();
                return;
            }
            try {
                Intent view = new Intent(Intent.ACTION_VIEW).setData(u)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
                startActivity(view);
            } catch (Throwable err) {
                Toast.makeText(this, "Файл сохранён в Загрузки/NexusFlow", Toast.LENGTH_LONG).show();
            }
        });
        LinearLayout.LayoutParams opLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        opLp.leftMargin = dp(6);
        rxBtnRow.addView(openPcFileBtn, opLp);
        xferCard.addView(rxBtnRow);
        col.addView(xferCard, cardLp());

        // Card 2: Permissions & Test
        LinearLayout permCard = makeGlassCard();
        permCardRef = permCard;
        permTitleView = new TextView(this);
        permTitleView.setText("Доступ к уведомлениям");
        permTitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        permTitleView.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        permCard.addView(permTitleView);

        notifAccessText = new TextView(this);
        notifAccessText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        notifAccessText.setPadding(0, dp(6), 0, dp(14));
        permCard.addView(notifAccessText);

        notifBtn = makePrimaryButton("Открыть настройки доступа");
        notifBtn.setOnClickListener(v -> {
            try {
                startActivity(new Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS));
            } catch (Throwable t) {
                Toast.makeText(this, "Откройте Настройки -> Доступ к уведомлениям", Toast.LENGTH_LONG).show();
            }
        });
        permCard.addView(notifBtn);

        appInfoBtn = makeSecondaryButton("О приложении (если тумблер серый)");
        LinearLayout.LayoutParams infoLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        infoLp.topMargin = dp(8);
        appInfoBtn.setOnClickListener(v -> {
            try {
                Intent i = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                    Uri.parse("package:" + getPackageName()));
                startActivity(i);
                Toast.makeText(this, "Нажмите ⋮ сверху справа -> Разрешить ограниченные настройки", Toast.LENGTH_LONG).show();
            } catch (Throwable ignored) {}
        });
        permCard.addView(appInfoBtn, infoLp);

        filterSummaryText = new TextView(this);
        filterSummaryText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        filterSummaryText.setPadding(0, dp(12), 0, dp(6));
        permCard.addView(filterSummaryText);

        filterBtn = makeSecondaryButton("Выбрать приложения для Острова");
        filterBtn.setOnClickListener(v -> openAppFilterDialog());
        permCard.addView(filterBtn);

        testBtn = makeSecondaryButton("Отправить тест на Остров ПК");
        LinearLayout.LayoutParams testLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        testLp.topMargin = dp(10);
        testBtn.setOnClickListener(v -> {
            if (!BridgeCore.isPaired(this)) {
                Toast.makeText(this, "Сначала введите код на ПК во вкладке «Остров»", Toast.LENGTH_SHORT).show();
                return;
            }
            BridgeCore.enqueueNotification(this, "NexusFlow Mobile", "Тест по Wi-Fi", "Уведомления приходят на Остров!");
            Toast.makeText(this,
                BridgeCore.isConnected() ? "Тест отправлен на Остров ПК ✓" : "Добавлено в очередь — проверьте связь с ПК",
                Toast.LENGTH_SHORT).show();
        });
        permCard.addView(testBtn, testLp);
        col.addView(permCard, cardLp());

        // Card 3: Remote PC Power (Wake-on-LAN & Shutdown / Sleep)
        LinearLayout powerCard = makeGlassCard();
        powerTitleView = new TextView(this);
        powerTitleView.setText("Управление питанием ПК");
        powerTitleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        powerTitleView.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        powerCard.addView(powerTitleView);

        powerInfoText = new TextView(this);
        powerInfoText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        powerInfoText.setPadding(0, dp(6), 0, dp(14));
        powerCard.addView(powerInfoText);

        LinearLayout powerRow = new LinearLayout(this);
        powerRow.setOrientation(LinearLayout.HORIZONTAL);

        wakeBtn = makeStyledButton("Включить ПК", "#FF143528", "#AA34D399");
        LinearLayout.LayoutParams wLp = new LinearLayout.LayoutParams(
            0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        wLp.rightMargin = dp(6);
        wakeBtn.setOnClickListener(v -> {
            BridgeCore.sendWakeOnLan(this, (ok, msg) ->
                Toast.makeText(this, msg, Toast.LENGTH_LONG).show());
        });
        powerRow.addView(wakeBtn, wLp);

        shutdownBtn = makeStyledButton("Выключить ПК", "#FF381318", "#FFD71921");
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(
            0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        sLp.leftMargin = dp(6);
        shutdownBtn.setOnClickListener(v -> confirmPowerCommand("SHUTDOWN", "Выключить ПК?"));
        powerRow.addView(shutdownBtn, sLp);
        powerCard.addView(powerRow);

        sleepBtn = makeSecondaryButton("Перевести ПК в сон");
        LinearLayout.LayoutParams slpLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        slpLp.topMargin = dp(10);
        sleepBtn.setOnClickListener(v -> confirmPowerCommand("SLEEP", "Перевести ПК в спящий режим?"));
        powerCard.addView(sleepBtn, slpLp);

        col.addView(powerCard, cardLp());

        scroll.addView(col);
        root.addView(scroll, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        return root;
    }

    private View makeThemePreviewView(final ThemePalette tp) {
        return new View(this) {
            private final Paint pBg = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pCard = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pDot = new Paint(Paint.ANTI_ALIAS_FLAG);
            private final Paint pCheck = new Paint(Paint.ANTI_ALIAS_FLAG);

            @Override
            protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                float w = getWidth(), h = getHeight();
                if (w <= 0 || h <= 0) return;
                float r = dp(10);
                float pad = dp(2);
                RectF box = new RectF(pad, pad, w - pad, h - pad);

                pBg.setShader(new LinearGradient(0, box.top, 0, box.bottom, tp.bgTop, tp.bgBottom, Shader.TileMode.CLAMP));
                canvas.drawRoundRect(box, r, r, pBg);

                if (tp.dotStyle) {
                    pDot.setColor(0x44FFFFFF);
                    for (float gx = box.left + dp(8); gx < box.right - dp(6); gx += dp(8)) {
                        for (float gy = box.top + dp(6); gy < box.bottom - dp(5); gy += dp(7)) {
                            canvas.drawCircle(gx, gy, dp(1) * 0.7f, pDot);
                        }
                    }
                    pDot.setColor(0xFFD71921);
                    canvas.drawCircle(box.left + w * 0.14f, box.top + h * 0.24f, dp(2), pDot);
                } else if (tp.holiday) {
                    pDot.setColor(0xD2FFD760);
                    canvas.drawCircle(box.left + w * 0.16f, box.top + h * 0.24f, dp(2), pDot);
                    canvas.drawCircle(box.left + w * 0.78f, box.top + h * 0.28f, dp(1) * 1.5f, pDot);
                    pDot.setColor(0xC38CE6FF);
                    canvas.drawCircle(box.left + w * 0.30f, box.top + h * 0.18f, dp(1) * 1.5f, pDot);
                }

                // 3 layered mini cards matching PC DrawThemePreviewTile
                float cardW = box.width() * 0.24f;
                float cardH = box.height() * 0.38f;
                float cy = box.top + box.height() * 0.54f;
                float cx = box.centerX();
                for (int i = -1; i <= 1; i++) {
                    float sc = (i == 0) ? 1.12f : 0.90f;
                    float cw = cardW * sc, ch = cardH * sc;
                    float ccx = cx + i * (cardW * 1.14f);
                    RectF cr = new RectF(ccx - cw * 0.5f, cy - ch * 0.5f, ccx + cw * 0.5f, cy + ch * 0.5f);
                    pCard.setColor(tp.row);
                    canvas.drawRoundRect(cr, dp(4), dp(4), pCard);
                    pStroke.setStyle(Paint.Style.STROKE);
                    pStroke.setStrokeWidth(i == 0 ? dp(1) * 1.3f : dp(1) * 0.8f);
                    pStroke.setColor((tp.accent & 0x00FFFFFF) | (i == 0 ? 0xEB000000 : 0x5C000000));
                    canvas.drawRoundRect(cr, dp(4), dp(4), pStroke);
                }

                boolean sel = (curTheme.id == tp.id);
                pStroke.setStyle(Paint.Style.STROKE);
                pStroke.setStrokeWidth(sel ? dp(2) : dp(1));
                pStroke.setColor(sel ? tp.accent : tp.border);
                canvas.drawRoundRect(box, r, r, pStroke);

                if (sel) {
                    float br = dp(7);
                    float bx = box.right - br - dp(4);
                    float by = box.top + br + dp(4);
                    pCheck.setStyle(Paint.Style.FILL);
                    pCheck.setColor(tp.accent);
                    canvas.drawCircle(bx, by, br, pCheck);
                    pStroke.setStrokeWidth(dp(1) * 1.6f);
                    pStroke.setColor(tp.accentText);
                    canvas.drawLine(bx - br * 0.38f, by, bx - br * 0.08f, by + br * 0.32f, pStroke);
                    canvas.drawLine(bx - br * 0.08f, by + br * 0.32f, bx + br * 0.42f, by - br * 0.30f, pStroke);
                }
            }
        };
    }

    private void applyTheme(int themeId, boolean persist) {
        curTheme = findTheme(themeId);
        if (persist) BridgeCore.setThemeId(this, curTheme.id);

        try {
            Window w = getWindow();
            w.setStatusBarColor(curTheme.bgTop);
            w.setNavigationBarColor(curTheme.bgBottom);
            View decor = w.getDecorView();
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController ic = decor.getWindowInsetsController();
                if (ic != null) {
                    int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                             | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                    ic.setSystemBarsAppearance(curTheme.dark ? 0 : mask, mask);
                }
            } else {
                int vis = decor.getSystemUiVisibility();
                if (curTheme.dark) {
                    vis &= ~View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR;
                    if (Build.VERSION.SDK_INT >= 26) vis &= ~View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                } else {
                    vis |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR;
                    if (Build.VERSION.SDK_INT >= 26) vis |= View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                }
                decor.setSystemUiVisibility(vis);
            }
        } catch (Throwable ignored) {}

        Typeface headFont = curTheme.dotStyle
            ? dotTypeface
            : Typeface.create("sans-serif-medium", Typeface.BOLD);
        Typeface codeFont = curTheme.dotStyle ? dotTypeface : Typeface.MONOSPACE;

        brandView.setTypeface(headFont, curTheme.dotStyle ? Typeface.NORMAL : Typeface.BOLD);
        brandView.setTextColor(curTheme.text);
        subView.setTextColor(curTheme.muted);
        themeLabelView.setTextColor(curTheme.muted);
        codeLabelView.setTextColor(curTheme.muted);
        codeView.setTypeface(codeFont, curTheme.dotStyle ? Typeface.NORMAL : Typeface.BOLD);
        codeView.setTextColor(curTheme.text);
        wifiHintView.setTextColor(curTheme.muted);
        permTitleView.setTextColor(curTheme.text);
        notifAccessText.setTextColor(curTheme.muted);
        filterSummaryText.setTextColor(curTheme.muted);
        powerTitleView.setTextColor(curTheme.text);
        powerInfoText.setTextColor(curTheme.muted);
        if (xferTitleView != null) xferTitleView.setTextColor(curTheme.text);
        if (xferStatusView != null) xferStatusView.setTextColor(curTheme.muted);
        if (pcTextPreviewView != null) pcTextPreviewView.setTextColor(curTheme.text);
        if (autoClipSwitch != null) autoClipSwitch.setTextColor(curTheme.muted);
        if (xferInput != null) {
            xferInput.setTextColor(curTheme.text);
            xferInput.setHintTextColor(curTheme.muted);
            GradientDrawable igd = new GradientDrawable();
            igd.setColor(curTheme.row);
            igd.setCornerRadius(dp(12));
            igd.setStroke(dp(1), curTheme.border);
            xferInput.setBackground(igd);
        }

        for (LinearLayout card : glassCards) {
            GradientDrawable gd = new GradientDrawable();
            gd.setColor(curTheme.panel);
            gd.setCornerRadius(dp(20));
            gd.setStroke(dp(1), curTheme.border);
            card.setBackground(gd);
        }

        styleButton(notifBtn, curTheme.accent, curTheme.accentText, curTheme.accent);
        if (sendTextBtn != null) styleButton(sendTextBtn, curTheme.accent, curTheme.accentText, curTheme.accent);
        for (TextView btn : secondaryButtons) {
            styleButton(btn, curTheme.panel2, curTheme.text, curTheme.border);
        }

        for (ThemeTileHolder holder : themeTiles) {
            holder.preview.invalidate();
            holder.label.setTextColor(holder.palette.id == curTheme.id ? curTheme.text : curTheme.muted);
        }

        if (glowCanvas != null) glowCanvas.invalidate();
        refreshStatusPillStyle();
    }

    private void refreshStatusPillStyle() {
        boolean connected = BridgeCore.isConnected();
        boolean hasListener = BridgeCore.isNotificationAccessEnabled(this);
        statusPill.setTextColor(curTheme.text);
        int stroke = !hasListener
            ? Color.parseColor("#CCF59E0B")
            : (connected ? Color.parseColor("#AA34D399") : curTheme.border);
        statusPill.setBackground(makePillBg(curTheme.panel2, stroke));
        if (permCardRef != null && !hasListener) {
            GradientDrawable gd = new GradientDrawable();
            gd.setColor(curTheme.panel);
            gd.setCornerRadius(dp(20));
            gd.setStroke(dp(2), Color.parseColor("#CCF59E0B"));
            permCardRef.setBackground(gd);
        }
    }

    private void refreshUi() {
        String code = BridgeCore.getOrCreatePairCode(this);
        String spaced = code.length() == 6 ? (code.substring(0, 3) + " " + code.substring(3)) : code;
        codeView.setText(spaced);

        boolean connected = BridgeCore.isConnected();
        boolean paired = BridgeCore.isPaired(this);
        boolean hasListener = BridgeCore.isNotificationAccessEnabled(this);
        String status = BridgeCore.getStatusText();
        if (connected && !hasListener) {
            statusPill.setText("⚠ ПК подключён, но выключен Доступ к уведомлениям!");
        } else {
            statusPill.setText((connected ? "● " : "○ ") + status);
        }
        refreshStatusPillStyle();

        if (permCardRef != null) {
            GradientDrawable gd = new GradientDrawable();
            gd.setColor(curTheme.panel);
            gd.setCornerRadius(dp(20));
            gd.setStroke(dp(!hasListener ? 2 : 1), !hasListener ? Color.parseColor("#CCF59E0B") : curTheme.border);
            permCardRef.setBackground(gd);
        }

        String wifiHint = isWifiActive()
            ? "Откройте NexusFlow на ПК → «Остров» и введите этот код"
            : "Включите Wi-Fi на телефоне в ту же сеть, что и ПК";
        wifiHintView.setText(wifiHint);

        notifAccessText.setText(hasListener
            ? "Доступ выдан ✓ Все новые уведомления автоматически летят на ПК"
            : "⚠ УВЕДОМЛЕНИЯ НЕ ПЕРЕСЫЛАЮТСЯ — разрешение выключено!\n1) Если тумблер серый (Android 13–15 / Nothing OS): нажмите «Разрешить ограниченные» → меню ⋮ сверху справа → Разрешить ограниченные настройки.\n2) Затем нажмите «Выдать доступ к уведомлениям» и включите NexusFlow Mobile.");
        notifBtn.setText(hasListener ? "Управление доступом к уведомлениям" : "2. Выдать доступ к уведомлениям");
        appInfoBtn.setText("1. О приложении (⋮ → Разрешить ограниченные)");
        appInfoBtn.setVisibility(hasListener ? View.GONE : View.VISIBLE);
        boolean filterOn = BridgeCore.isAppFilterEnabled(this);
        int selCount = BridgeCore.getAllowedPackages(this).size();
        filterSummaryText.setText(filterOn
            ? ("Фильтр включён: приходят уведомления от " + selCount + " прил.")
            : "Фильтр выкл.: на Остров приходят уведомления от всех приложений");
        testBtn.setAlpha(paired ? 1.0f : 0.45f);

        String mac = BridgeCore.getSavedPrimaryMac(this);
        String pcName = BridgeCore.getPairedPcName(this);
        if (mac.isEmpty()) {
            powerInfoText.setText("Привяжите ПК кодом — сохранится MAC-адрес для включения (Wake-on-LAN)");
        } else {
            powerInfoText.setText("ПК: " + (pcName.isEmpty() ? "привязан" : pcName) + " · MAC: " + mac + "\nДля включения из выкл. состояния включите Wake-on-LAN в BIOS");
        }
        wakeBtn.setAlpha(!mac.isEmpty() ? 1.0f : 0.45f);
        shutdownBtn.setAlpha(paired ? 1.0f : 0.45f);
        sleepBtn.setAlpha(paired ? 1.0f : 0.45f);

        if (xferStatusView != null) {
            xferStatusView.setText(BridgeCore.getLastTransferStatus());
        }
        if (pcTextPreviewView != null) {
            String pt = BridgeCore.getLastPcText();
            if (pt == null || pt.isEmpty()) {
                pcTextPreviewView.setText("Текст с ПК: пока нет входящих сообщений");
                pcTextPreviewView.setTextColor(curTheme.muted);
            } else {
                String single = pt.replace('\n', ' ').replace('\r', ' ');
                if (single.length() > 110) single = single.substring(0, 109) + "…";
                pcTextPreviewView.setText("Текст с ПК (" + pt.length() + " симв.): " + single);
                pcTextPreviewView.setTextColor(curTheme.text);
            }
        }
        if (copyPcTextBtn != null) copyPcTextBtn.setAlpha(!BridgeCore.getLastPcText().isEmpty() ? 1.0f : 0.45f);
        if (openPcFileBtn != null) openPcFileBtn.setAlpha(BridgeCore.getLastReceivedFileUri() != null ? 1.0f : 0.45f);
        if (sendTextBtn != null) sendTextBtn.setAlpha(paired ? 1.0f : 0.45f);
        if (pasteSendBtn != null) pasteSendBtn.setAlpha(paired ? 1.0f : 0.45f);
        if (pickFileBtn != null) pickFileBtn.setAlpha(paired ? 1.0f : 0.45f);
    }

    private void confirmPowerCommand(String cmd, String title) {
        if (!BridgeCore.isPaired(this)) {
            Toast.makeText(this, "Сначала привяжите ПК кодом на вкладке «Остров»", Toast.LENGTH_SHORT).show();
            return;
        }
        String pcName = BridgeCore.getPairedPcName(this);
        int dlgTheme = curTheme.dark
            ? android.R.style.Theme_DeviceDefault_Dialog_Alert
            : android.R.style.Theme_DeviceDefault_Light_Dialog_Alert;
        new AlertDialog.Builder(this, dlgTheme)
            .setTitle(title)
            .setMessage("ПК: " + (pcName.isEmpty() ? "привязанное устройство" : pcName))
            .setPositiveButton("Подтвердить", (d, w) -> BridgeCore.sendPowerCommand(
                this, cmd, (ok, msg) -> Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()))
            .setNegativeButton("Отмена", null)
            .show();
    }

    private static final class AppItem {
        final String label;
        final String pkg;
        final Drawable icon;
        AppItem(String label, String pkg, Drawable icon) {
            this.label = label;
            this.pkg = pkg;
            this.icon = icon;
        }
    }

    private static boolean isMessengerPkg(String pkg) {
        if (pkg == null) return false;
        String p = pkg.toLowerCase(Locale.ROOT);
        return p.contains("telegram") || p.contains("whatsapp") || p.contains("discord") ||
               p.contains("vkontakte") || p.contains("com.vk.") || p.contains("viber") ||
               p.contains("messaging") || p.contains("mms") || p.contains("gmail") ||
               p.contains("instagram") || p.contains("tam") || p.contains("max");
    }

    private void openAppFilterDialog() {
        boolean initFilter = BridgeCore.isAppFilterEnabled(this);
        Set<String> selected = new HashSet<>(BridgeCore.getAllowedPackages(this));

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(16), dp(14), dp(16), dp(10));
        GradientDrawable rootBg = new GradientDrawable();
        rootBg.setColor(curTheme.panel);
        rootBg.setCornerRadius(dp(16));
        root.setBackground(rootBg);

        LinearLayout modeRow = new LinearLayout(this);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        modeRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView modeLbl = new TextView(this);
        modeLbl.setText("Фильтр: только отмеченные");
        modeLbl.setTextColor(curTheme.text);
        modeLbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        LinearLayout.LayoutParams mlLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        modeRow.addView(modeLbl, mlLp);

        Switch modeSwitch = new Switch(this);
        modeSwitch.setChecked(initFilter);
        modeRow.addView(modeSwitch);
        root.addView(modeRow);

        EditText search = new EditText(this);
        search.setHint("Поиск приложения по названию...");
        search.setTextColor(curTheme.text);
        search.setHintTextColor(curTheme.muted);
        search.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        search.setSingleLine(true);
        search.setPadding(dp(12), dp(9), dp(12), dp(9));
        GradientDrawable searchBg = new GradientDrawable();
        searchBg.setColor(curTheme.panel2);
        searchBg.setCornerRadius(dp(12));
        searchBg.setStroke(dp(1), curTheme.border);
        search.setBackground(searchBg);
        LinearLayout.LayoutParams srLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        srLp.topMargin = dp(10);
        root.addView(search, srLp);

        LinearLayout quickRow = new LinearLayout(this);
        quickRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams qrLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        qrLp.topMargin = dp(8);
        TextView msgBtn = makeStyledButton("Мессенджеры", String.format("#%08X", curTheme.panel2), String.format("#%08X", curTheme.accent));
        msgBtn.setTextColor(curTheme.text);
        msgBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        msgBtn.setPadding(dp(10), dp(7), dp(10), dp(7));
        TextView clrBtn = makeStyledButton("Снять всё", String.format("#%08X", curTheme.panel2), String.format("#%08X", curTheme.border));
        clrBtn.setTextColor(curTheme.muted);
        clrBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        clrBtn.setPadding(dp(10), dp(7), dp(10), dp(7));
        LinearLayout.LayoutParams q1 = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        q1.rightMargin = dp(6);
        LinearLayout.LayoutParams q2 = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f);
        q2.leftMargin = dp(6);
        quickRow.addView(msgBtn, q1);
        quickRow.addView(clrBtn, q2);
        root.addView(quickRow, qrLp);

        TextView loading = new TextView(this);
        loading.setText("Загрузка приложений и иконок...");
        loading.setTextColor(curTheme.muted);
        loading.setPadding(0, dp(14), 0, dp(14));
        loading.setGravity(Gravity.CENTER);
        root.addView(loading);

        final List<AppItem> allApps = new ArrayList<>();
        final List<AppItem> visibleApps = new ArrayList<>();

        ListView listView = new ListView(this);
        listView.setDividerHeight(dp(6));
        listView.setDivider(new android.graphics.drawable.ColorDrawable(Color.TRANSPARENT));
        LinearLayout.LayoutParams lvLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, dp(340));
        lvLp.topMargin = dp(10);
        listView.setVisibility(View.GONE);
        root.addView(listView, lvLp);

        ArrayAdapter<AppItem> adapter = new ArrayAdapter<AppItem>(this, 0, visibleApps) {
            @Override
            public View getView(int position, View convertView, ViewGroup parent) {
                LinearLayout row;
                ImageView ico;
                TextView title;
                TextView sub;
                CheckBox cb;
                if (convertView == null) {
                    row = new LinearLayout(MainActivity.this);
                    row.setOrientation(LinearLayout.HORIZONTAL);
                    row.setGravity(Gravity.CENTER_VERTICAL);
                    row.setPadding(dp(10), dp(8), dp(10), dp(8));
                    GradientDrawable rb = new GradientDrawable();
                    rb.setColor(curTheme.row);
                    rb.setCornerRadius(dp(12));
                    rb.setStroke(dp(1), curTheme.border);
                    row.setBackground(rb);

                    ico = new ImageView(MainActivity.this);
                    LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(dp(38), dp(38));
                    ilp.rightMargin = dp(12);
                    row.addView(ico, ilp);

                    LinearLayout col = new LinearLayout(MainActivity.this);
                    col.setOrientation(LinearLayout.VERTICAL);
                    title = new TextView(MainActivity.this);
                    title.setTextColor(curTheme.text);
                    title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
                    title.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
                    title.setSingleLine(true);
                    sub = new TextView(MainActivity.this);
                    sub.setTextColor(curTheme.muted);
                    sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
                    sub.setSingleLine(true);
                    col.addView(title);
                    col.addView(sub);
                    row.addView(col, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f));

                    cb = new CheckBox(MainActivity.this);
                    cb.setClickable(false);
                    cb.setFocusable(false);
                    row.addView(cb);
                } else {
                    row = (LinearLayout) convertView;
                    ico = (ImageView) row.getChildAt(0);
                    LinearLayout col = (LinearLayout) row.getChildAt(1);
                    title = (TextView) col.getChildAt(0);
                    sub = (TextView) col.getChildAt(1);
                    cb = (CheckBox) row.getChildAt(2);
                }
                AppItem item = getItem(position);
                if (item != null) {
                    if (item.icon != null) ico.setImageDrawable(item.icon);
                    else ico.setImageResource(R.mipmap.ic_launcher);
                    title.setText(item.label);
                    sub.setText(item.pkg);
                    cb.setChecked(selected.contains(item.pkg));
                }
                return row;
            }
        };
        listView.setAdapter(adapter);

        Runnable renderRows = () -> {
            String q = search.getText() == null ? "" : search.getText().toString().trim().toLowerCase(Locale.ROOT);
            visibleApps.clear();
            for (AppItem item : allApps) {
                if (!q.isEmpty() && !item.label.toLowerCase(Locale.ROOT).contains(q)
                    && !item.pkg.toLowerCase(Locale.ROOT).contains(q)) {
                    continue;
                }
                visibleApps.add(item);
            }
            adapter.notifyDataSetChanged();
        };

        listView.setOnItemClickListener((parent, view, position, id) -> {
            if (position < 0 || position >= visibleApps.size()) return;
            AppItem item = visibleApps.get(position);
            if (selected.contains(item.pkg)) selected.remove(item.pkg);
            else {
                selected.add(item.pkg);
                if (!modeSwitch.isChecked()) modeSwitch.setChecked(true);
            }
            adapter.notifyDataSetChanged();
        });

        msgBtn.setOnClickListener(v -> {
            for (AppItem item : allApps) {
                if (isMessengerPkg(item.pkg)) selected.add(item.pkg);
            }
            modeSwitch.setChecked(true);
            adapter.notifyDataSetChanged();
        });
        clrBtn.setOnClickListener(v -> {
            selected.clear();
            adapter.notifyDataSetChanged();
        });

        search.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) { renderRows.run(); }
            @Override public void afterTextChanged(Editable s) {}
        });

        new Thread(() -> {
            PackageManager pm = getPackageManager();
            Intent main = new Intent(Intent.ACTION_MAIN, null);
            main.addCategory(Intent.CATEGORY_LAUNCHER);
            List<ResolveInfo> resolved = pm.queryIntentActivities(main, 0);
            Set<String> seen = new HashSet<>();
            List<AppItem> loaded = new ArrayList<>();
            for (ResolveInfo ri : resolved) {
                if (ri.activityInfo == null || ri.activityInfo.packageName == null) continue;
                String pkg = ri.activityInfo.packageName;
                if (getPackageName().equals(pkg) || !seen.add(pkg)) continue;
                CharSequence lbl = ri.loadLabel(pm);
                String name = (lbl != null && lbl.length() > 0) ? lbl.toString() : pkg;
                Drawable icon = null;
                try { icon = ri.loadIcon(pm); } catch (Throwable ignored) {}
                loaded.add(new AppItem(name, pkg, icon));
            }
            Collections.sort(loaded, (a, b) -> {
                boolean sa = selected.contains(a.pkg);
                boolean sb = selected.contains(b.pkg);
                if (sa != sb) return sa ? -1 : 1;
                return a.label.compareToIgnoreCase(b.label);
            });
            runOnUiThread(() -> {
                loading.setVisibility(View.GONE);
                listView.setVisibility(View.VISIBLE);
                allApps.clear();
                allApps.addAll(loaded);
                renderRows.run();
            });
        }, "NF-AppList").start();

        int dlgTheme = curTheme.dark
            ? android.R.style.Theme_DeviceDefault_Dialog_Alert
            : android.R.style.Theme_DeviceDefault_Light_Dialog_Alert;
        new AlertDialog.Builder(this, dlgTheme)
            .setTitle("Уведомления на Остров")
            .setView(root)
            .setPositiveButton("Сохранить", (d, w) -> {
                BridgeCore.setAppFilterEnabled(this, modeSwitch.isChecked());
                BridgeCore.setAllowedPackages(this, selected);
                refreshUi();
            })
            .setNeutralButton("Все приложения", (d, w) -> {
                BridgeCore.setAppFilterEnabled(this, false);
                refreshUi();
            })
            .setNegativeButton("Отмена", null)
            .show();
    }

    private boolean isNotificationServiceEnabled() {
        try {
            String flat = Settings.Secure.getString(getContentResolver(), "enabled_notification_listeners");
            if (flat == null) return false;
            ComponentName cn = new ComponentName(this, NotificationCatcherService.class);
            return flat.contains(cn.flattenToString()) || flat.contains(getPackageName());
        } catch (Throwable ignored) {
            return false;
        }
    }

    private boolean isWifiActive() {
        try {
            WifiManager wm = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            if (wm == null || !wm.isWifiEnabled()) return false;
            WifiInfo info = wm.getConnectionInfo();
            return info != null && info.getNetworkId() != -1;
        } catch (Throwable ignored) {
            return true;
        }
    }

    private LinearLayout makeGlassCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        int p = dp(20);
        card.setPadding(p, p, p, p);
        glassCards.add(card);
        return card;
    }

    private LinearLayout.LayoutParams cardLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(16);
        return lp;
    }

    private GradientDrawable makePillBg(int fill, int stroke) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fill);
        gd.setCornerRadius(dp(999));
        gd.setStroke(dp(1), stroke);
        return gd;
    }

    private TextView makePrimaryButton(String label) {
        return makeBaseButton(label);
    }

    private TextView makeSecondaryButton(String label) {
        TextView btn = makeBaseButton(label);
        secondaryButtons.add(btn);
        return btn;
    }

    private TextView makeBaseButton(String label) {
        TextView btn = new TextView(this);
        btn.setText(label);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        btn.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(14), dp(13), dp(14), dp(13));
        return btn;
    }

    private void styleButton(TextView btn, int fill, int textCol, int stroke) {
        btn.setTextColor(textCol);
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fill);
        gd.setCornerRadius(dp(14));
        gd.setStroke(dp(1), stroke);
        btn.setBackground(gd);
    }

    private TextView makeStyledButton(String label, String fillHex, String strokeHex) {
        TextView btn = makeBaseButton(label);
        styleButton(btn, Color.parseColor(fillHex), Color.WHITE, Color.parseColor(strokeHex));
        return btn;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}

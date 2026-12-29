package com.dmc4recomp.android;

import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.PopupWindow;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.util.Locale;

public class MainActivity extends NativeActivity {
    static {
        System.loadLibrary("dmc4recomp");
    }

    public static native void nativeSetTouchState(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    public static native void nativeSetGameDir(String path);
    public static native float nativeGetFps();
    public static native void nativeSetGraphicsOptions(
        int resCapH, int shadowMax, int fpsCap,
        int screenMode, boolean nearestUpscale, int maxAniso,
        boolean skipFxaa, boolean skipGrain, boolean skipBloom,
        boolean skipShadowBlur, boolean halfRateShadows, boolean halfResTex);
    public static native void nativeSetShaderOptions(boolean asyncShaders);
    public static native void nativeClearShaderCache();
    public static native int[] nativeGetPrewarmProgress();
    public static native int[] nativeGetPrepProgress();
    public static native String nativeGetPrepError();
    public static native boolean nativePollPhysicalGamepad();
    public static native void nativeSetCheats(boolean doorSkip, boolean godMode, boolean infAmmo, boolean skipIntro, boolean infInk);
    public static native void nativeTriggerCheatAction(int action);

    private static final String TAG = "DMC4Recomp";
    private static final int REQ_TREE = 1001;
    private static final int REQ_STORAGE = 1002;
    private static final String PREFS = "dmc4_recomp_prefs";
    private static final String KEY_DIR = "game_dir";
    private static final String KEY_SHOW_FPS = "show_fps";
    private static final String KEY_OPACITY = "ctrl_opacity";
    private static final String KEY_SCALE = "ctrl_scale";
    private static final String KEY_RES_CAP = "res_cap_h";
    private static final String KEY_SHADOW_MAX = "shadow_max";
    private static final String KEY_FPS_CAP = "fps_cap";
    private static final String KEY_ASYNC_SHADERS = "gfx_async_shaders";
    private static final String KEY_SCREEN_MODE = "gfx_screen_mode";
    private static final String KEY_NEAREST = "gfx_nearest";
    private static final String KEY_ANISO = "gfx_aniso";
    private static final String KEY_SKIP_FXAA = "gfx_skip_fxaa";
    private static final String KEY_SKIP_GRAIN = "gfx_skip_grain";
    private static final String KEY_SKIP_BLOOM = "gfx_skip_bloom";
    private static final String KEY_SKIP_SH_BLUR = "gfx_skip_sh_blur";
    private static final String KEY_HALF_SH = "gfx_half_sh";
    private static final String KEY_HALF_TEX = "gfx_half_tex";
    private static final String KEY_AUTO_HIDE_PAD = "ctrl_auto_hide_pad";
    private static final String KEY_HAPTICS = "ctrl_haptics";
    private static final String KEY_DYNAMIC_LS = "ctrl_dynamic_ls";
    private static final String KEY_CTRL_STYLE = "ctrl_style";
    private static final String KEY_AIM_MODE = "ctrl_aim_mode";
    private static final String KEY_QUICK_FIRE = "ctrl_quick_fire";
    private static final String KEY_QF_AIM_RT = "ctrl_qf_aim_rt";
    private static final String KEY_QF_BTN_X = "ctrl_qf_btn_x";
    private static final String KEY_CHEAT_DOOR_SKIP = "cheat_door_skip";
    private static final String KEY_CHEAT_GOD_MODE = "cheat_god_mode";
    private static final String KEY_CHEAT_INF_AMMO = "cheat_inf_ammo";
    private static final String KEY_CHEAT_SKIP_INTRO = "cheat_skip_intro";
    private static final String KEY_CHEAT_INF_INK = "cheat_inf_ink";

    private static final int[] RES_VALUES = new int[] { 360, 480, 520, 540, 720, 900, 1080, 0 };
    private static final String[] RES_LABELS = new String[] { "360p", "480p", "520p", "540p", "720p", "900p", "1080p", "Native" };
    private static final int[] SHADOW_VALUES = new int[] { 768, 1536, 3072, 0 };
    private static final String[] SHADOW_LABELS = new String[] { "Ultra Low", "Low", "Med", "Native" };
    private static final int[] FPS_VALUES = new int[] { 30, 60, 120, 0 };
    private static final String[] FPS_LABELS = new String[] { "30", "60", "120", "Max" };
    private static final int[] ANISO_VALUES = new int[] { 1, 2, 4, 8 };
    private static final String[] ANISO_LABELS = new String[] { "Off", "2x", "4x", "8x" };
    private static final int[] SCREEN_VALUES = new int[] { 0, 1, 2, 3 };
    private static final String[] SCREEN_LABELS = new String[] { "Fit", "Smart", "Zoom", "Stretch" };

    private PopupWindow overlayPopup;
    private TouchOverlayView touchView;
    private LinearLayout setupPanel;
    private TextView statusText;
    private Button permBtn;

    private FrameLayout prewarmPanel;
    private TextView prewarmText;
    private TextView prewarmSubText;
    private ProgressBar prewarmBar;
    private TextView shaderCacheInfoText;
    private CheckBox asyncShadersCheckBox;
    private boolean asyncShaders = true;
    private long shaderHudHideAtMs = 0L;

    private TextView fpsText;
    private FrameLayout settingsBackdrop;
    private FrameLayout controlsBackdrop;
    private FrameLayout cheatsBackdrop;
    private CheckBox fpsCheckBox;
    private Button[] resBtns = new Button[RES_VALUES.length];
    private Button[] shadowBtns = new Button[SHADOW_VALUES.length];
    private Button[] fpsBtns = new Button[FPS_VALUES.length];
    private Button[] anisoBtns = new Button[ANISO_VALUES.length];
    private Button[] screenBtns = new Button[SCREEN_VALUES.length];
    private Button linearBtn, nearestBtn;
    private Button lsFixedBtn, lsDynamicBtn;
    private Button styleClassicBtn, styleModernBtn;
    private TextView styleModeNote;
    private int controlStyle = 0; // 0=Classic (Xbox), 1=Modern (DMC4 Action Icons)
    private Button aimTradBtn, aimToggleBtn, aimSlideBtn;
    private TextView aimModeNote;
    private CheckBox quickFireCheckBox;
    private LinearLayout qfConfigRow;
    private Button qfAimRbBtn, qfAimRtBtn, qfBtnABtn, qfBtnXBtn;
    private CheckBox fxaaCheckBox, grainCheckBox, bloomCheckBox;
    private CheckBox shBlurCheckBox, halfShCheckBox, halfTexCheckBox;
    private CheckBox autoHidePadCheckBox, hapticsCheckBox;
    private CheckBox doorSkipCheckBox, godModeCheckBox, infAmmoCheckBox, skipIntroCheckBox, infInkCheckBox;
    private Button restartBtn;
    private TextView gfxNoteText;
    private TextView opacityLabel;
    private SeekBar opacitySeek;
    private TextView scaleLabel;
    private SeekBar scaleSeek;
    private LinearLayout editBar;

    private boolean showFps = false;
    private float ctrlOpacity = 1.0f;
    private float ctrlScale = 1.0f;
    private int resCapH = 720;
    private int shadowMax = 1536;
    private int fpsCap = 0;
    private int screenMode = 0;
    private boolean gfxNearest = false;
    private int gfxAniso = 4;
    private boolean skipFxaa = false;
    private boolean skipGrain = false;
    private boolean skipBloom = false;
    private boolean skipShadowBlur = false;
    private boolean halfRateShadows = false;
    private boolean halfResTex = false;
    private boolean autoHidePad = true;
    private boolean touchHaptics = false;
    private boolean dynamicLs = true;
    private int aimMode = 0; // 0=Traditional (Hold), 1=Toggle Aim, 2=Slide Aim->Fire
    private boolean showQuickFire = false;
    private boolean qfAimRt = false; // false=RB, true=RT
    private boolean qfBtnX = false;  // false=A, true=X
    private boolean cheatDoorSkip = false;
    private boolean cheatGodMode = false;
    private boolean cheatInfAmmo = false;
    private boolean cheatSkipIntro = false;
    private boolean cheatInfInk = false;
    private int bootResCapH = 720;
    private int bootShadowMax = 1536;
    private boolean bootHalfResTex = false;
    private boolean launched = false;
    private boolean resumed = false;
    private boolean changingFolder = false;
    private String prepErrorMsg = "";

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            if (!resumed) return;
            if (launched) {
                if (showFps && fpsText != null) {
                    float fps = 0f;
                    try { fps = nativeGetFps(); } catch (Throwable ignored) {}
                    fpsText.setText(String.format(Locale.US, "%.1f FPS", fps));
                    if (fps >= 28f) fpsText.setTextColor(0xFF66EE77);
                    else if (fps >= 18f) fpsText.setTextColor(0xFFFFD54F);
                    else fpsText.setTextColor(0xFFFF6E6E);
                }
                if (autoHidePad && touchView != null) {
                    try {
                        if (nativePollPhysicalGamepad()) touchView.setHidden(true);
                    } catch (Throwable ignored) {}
                }
                if (prewarmPanel != null) {
                    try {
                        int[] prep = nativeGetPrepProgress();
                        if (prep != null && prep.length >= 3 && prep[0] != 0) {
                            int st = prep[0], d = prep[1], tot = prep[2];
                            if (st < 0) {
                                String err = "";
                                try { err = nativeGetPrepError(); } catch (Throwable ignored2) {}
                                prepErrorMsg = (err != null && !err.isEmpty())
                                    ? err : "Failed to prepare game files in selected folder.";
                                prewarmPanel.setVisibility(View.GONE);
                                launched = false;
                                refreshSetupState();
                                uiHandler.postDelayed(this, 400);
                                return;
                            }
                            prewarmPanel.setVisibility(View.VISIBLE);
                            if (st == 1) {
                                prewarmBar.setIndeterminate(true);
                                prewarmText.setText("Booting DMC4 SE...");
                            } else if (st == 2) {
                                prewarmBar.setIndeterminate(tot <= 0);
                                if (tot > 0) {
                                    prewarmBar.setMax(tot);
                                    prewarmBar.setProgress(Math.min(d, tot));
                                }
                                prewarmText.setText("Scanning Shader Archives... " + d + " / " + tot);
                            } else {
                                prewarmBar.setIndeterminate(tot <= 0);
                                if (tot > 0) {
                                    prewarmBar.setMax(tot);
                                    prewarmBar.setProgress(Math.min(d, tot));
                                }
                                prewarmText.setText("Converting Shaders to Vulkan... " + d + " / " + tot);
                            }
                            if (prewarmSubText != null) {
                                prewarmSubText.setText("One-time on-device setup — cached for instant future launches");
                            }
                            uiHandler.postDelayed(this, 100);
                            return;
                        }
                        int[] pw = nativeGetPrewarmProgress();
                        if (pw != null && pw.length >= 3) {
                            int done = pw[0], tot = pw[1], cached = pw[2];
                            if (shaderCacheInfoText != null) {
                                shaderCacheInfoText.setText("Vulkan Shader Cache: " + cached + " pipelines cached on disk");
                            }
                            long nowMs = android.os.SystemClock.uptimeMillis();
                            if (tot > 0 && done < tot) {
                                shaderHudHideAtMs = nowMs + 900L;
                                prewarmPanel.setVisibility(View.VISIBLE);
                                prewarmBar.setIndeterminate(false);
                                prewarmBar.setMax(tot);
                                prewarmBar.setProgress(Math.min(done, tot));
                                prewarmText.setText("Compiling Shaders... " + done + " / " + tot);
                                if (prewarmSubText != null) {
                                    prewarmSubText.setText("Async Vulkan Cache (" + cached + " cached) — zero stutter");
                                }
                                uiHandler.postDelayed(this, 150);
                                return;
                            } else if (prewarmPanel.getVisibility() == View.VISIBLE) {
                                if (nowMs < shaderHudHideAtMs) {
                                    prewarmBar.setMax(Math.max(1, tot));
                                    prewarmBar.setProgress(Math.max(1, tot));
                                    prewarmText.setText("Shaders Cached (" + cached + " pipelines)");
                                    uiHandler.postDelayed(this, 250);
                                    return;
                                }
                                prewarmPanel.setVisibility(View.GONE);
                            }
                        }
                    } catch (Throwable ignored) {}
                }
            }
            uiHandler.postDelayed(this, 400);
        }
    };

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable roundBg(int color, int radiusDp, int strokeColor, int strokeDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(color);
        gd.setCornerRadius(dp(radiusDp));
        if (strokeDp > 0) gd.setStroke(dp(strokeDp), strokeColor);
        return gd;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams wlp = getWindow().getAttributes();
            wlp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(wlp);
        }

        SharedPreferences sp = getSharedPreferences(PREFS, MODE_PRIVATE);
        showFps = sp.getBoolean(KEY_SHOW_FPS, false);
        ctrlOpacity = clamp(sp.getFloat(KEY_OPACITY, 1.0f), 0.15f, 1.0f);
        ctrlScale = clamp(sp.getFloat(KEY_SCALE, 1.0f), 0.60f, 1.50f);
        resCapH = sp.getInt(KEY_RES_CAP, 720);
        if (!inArray(resCapH, RES_VALUES)) resCapH = 720;
        shadowMax = sp.getInt(KEY_SHADOW_MAX, 1536);
        if (!inArray(shadowMax, SHADOW_VALUES)) shadowMax = 1536;
        fpsCap = sp.getInt(KEY_FPS_CAP, 0);
        if (!inArray(fpsCap, FPS_VALUES)) fpsCap = 0;
        asyncShaders = sp.getBoolean(KEY_ASYNC_SHADERS, true);
        screenMode = sp.getInt(KEY_SCREEN_MODE, 0);
        if (!inArray(screenMode, SCREEN_VALUES)) screenMode = 0;
        gfxNearest = sp.getBoolean(KEY_NEAREST, false);
        gfxAniso = sp.getInt(KEY_ANISO, 4);
        if (!inArray(gfxAniso, ANISO_VALUES)) gfxAniso = 4;
        skipFxaa = sp.getBoolean(KEY_SKIP_FXAA, false);
        skipGrain = sp.getBoolean(KEY_SKIP_GRAIN, false);
        skipBloom = sp.getBoolean(KEY_SKIP_BLOOM, false);
        skipShadowBlur = sp.getBoolean(KEY_SKIP_SH_BLUR, false);
        halfRateShadows = sp.getBoolean(KEY_HALF_SH, false);
        halfResTex = sp.getBoolean(KEY_HALF_TEX, false);
        autoHidePad = sp.getBoolean(KEY_AUTO_HIDE_PAD, true);
        touchHaptics = sp.getBoolean(KEY_HAPTICS, false);
        dynamicLs = sp.getBoolean(KEY_DYNAMIC_LS, true);
        controlStyle = sp.getInt(KEY_CTRL_STYLE, 0);
        if (controlStyle < 0 || controlStyle > 1) controlStyle = 0;
        aimMode = sp.getInt(KEY_AIM_MODE, 0);
        if (aimMode < 0 || aimMode > 2) aimMode = 0;
        showQuickFire = sp.getBoolean(KEY_QUICK_FIRE, false);
        qfAimRt = sp.getBoolean(KEY_QF_AIM_RT, false);
        qfBtnX = sp.getBoolean(KEY_QF_BTN_X, false);
        cheatDoorSkip = sp.getBoolean(KEY_CHEAT_DOOR_SKIP, false);
        cheatGodMode = sp.getBoolean(KEY_CHEAT_GOD_MODE, false);
        cheatInfAmmo = sp.getBoolean(KEY_CHEAT_INF_AMMO, false);
        cheatSkipIntro = sp.getBoolean(KEY_CHEAT_SKIP_INTRO, false);
        cheatInfInk = sp.getBoolean(KEY_CHEAT_INF_INK, false);
        bootResCapH = resCapH;
        bootShadowMax = shadowMax;
        bootHalfResTex = halfResTex;
        pushGraphicsOptions();
        pushCheats();

        FrameLayout root = new FrameLayout(this);

        touchView = new TouchOverlayView(this, sp, this::openSettingsMenu);
        touchView.setControlOpacity(ctrlOpacity);
        touchView.setControlScale(ctrlScale);
        touchView.setHapticsEnabled(touchHaptics);
        touchView.setDynamicLeftStick(dynamicLs);
        touchView.setControlStyle(controlStyle);
        touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
        root.addView(touchView, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        buildFpsHud(root);
        buildPrewarmUi(root);
        buildEditBar(root);
        buildSettingsUi(root);
        buildControlsUi(root);
        buildCheatsUi(root);

        buildSetupUi();
        root.addView(setupPanel, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        overlayPopup = new PopupWindow(root,
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, false);
        overlayPopup.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        overlayPopup.setClippingEnabled(false);
        overlayPopup.setTouchable(true);

        refreshSetupState();
        updateFpsVisibility();
        showOverlayWhenReady();
    }

    private void buildFpsHud(FrameLayout root) {
        fpsText = new TextView(this);
        fpsText.setText("0.0 FPS");
        fpsText.setTextColor(0xFF66EE77);
        fpsText.setTextSize(13f);
        fpsText.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        fpsText.setPadding(dp(8), dp(4), dp(8), dp(4));
        fpsText.setBackground(roundBg(0xB0101218, 6, 0x55FFFFFF, 1));
        fpsText.setClickable(false);
        fpsText.setFocusable(false);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.START);
        lp.leftMargin = dp(10);
        lp.topMargin = dp(8);
        root.addView(fpsText, lp);
    }

    private void buildPrewarmUi(FrameLayout root) {
        // Non-blocking sleek top-center floating HUD pill for live async Vulkan shader compilation
        prewarmPanel = new FrameLayout(this);
        prewarmPanel.setBackgroundColor(0x00000000);
        prewarmPanel.setVisibility(View.GONE);
        prewarmPanel.setClickable(false);
        prewarmPanel.setFocusable(false);

        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        box.setPadding(dp(14), dp(8), dp(14), dp(8));
        box.setBackground(roundBg(0xCC121722, 12, 0x884FC3F7, 1));

        prewarmText = new TextView(this);
        prewarmText.setText("Compiling Shaders...");
        prewarmText.setTextColor(0xFFE1F5FE);
        prewarmText.setTextSize(12.5f);
        prewarmText.setTypeface(Typeface.DEFAULT_BOLD);
        prewarmText.setPadding(0, 0, 0, dp(4));
        box.addView(prewarmText);

        prewarmBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        prewarmBar.setIndeterminate(false);
        prewarmBar.setMax(100);
        prewarmBar.setProgress(0);
        box.addView(prewarmBar, new LinearLayout.LayoutParams(dp(210), dp(8)));

        prewarmSubText = new TextView(this);
        prewarmSubText.setText("Cached automatically for fast future launches");
        prewarmSubText.setTextColor(0xFFB0BEC5);
        prewarmSubText.setTextSize(10.5f);
        prewarmSubText.setPadding(0, dp(3), 0, 0);
        box.addView(prewarmSubText);

        FrameLayout.LayoutParams blp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        blp.topMargin = dp(10);
        prewarmPanel.addView(box, blp);
        root.addView(prewarmPanel, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP));
    }

    private void buildEditBar(FrameLayout root) {
        editBar = new LinearLayout(this);
        editBar.setOrientation(LinearLayout.HORIZONTAL);
        editBar.setGravity(Gravity.CENTER_VERTICAL);
        editBar.setPadding(dp(12), dp(6), dp(12), dp(6));
        editBar.setBackground(roundBg(0xE0141822, 10, 0xAA4FC3F7, 1));
        editBar.setVisibility(View.GONE);

        TextView hint = new TextView(this);
        hint.setText("Move Mode: Drag any control");
        hint.setTextColor(Color.WHITE);
        hint.setTextSize(13f);
        hint.setTypeface(Typeface.DEFAULT_BOLD);
        hint.setPadding(0, 0, dp(12), 0);
        editBar.addView(hint);

        Button settingsBtn = makeSmallBtn("Settings", 0xFF3949AB);
        settingsBtn.setOnClickListener(v -> {
            setEditMode(false);
            openSettingsMenu();
        });
        editBar.addView(settingsBtn);

        Button resetBtn = makeSmallBtn("Reset", 0xFF546E7A);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.leftMargin = dp(6);
        resetBtn.setOnClickListener(v -> resetAllControlSettings());
        editBar.addView(resetBtn, rlp);

        Button doneBtn = makeSmallBtn("Done", 0xFF2E7D32);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.leftMargin = dp(6);
        doneBtn.setOnClickListener(v -> setEditMode(false));
        editBar.addView(doneBtn, dlp);

        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        lp.topMargin = dp(6);
        root.addView(editBar, lp);
    }

    private Button makeSmallBtn(String label, int bgColor) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(12f);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(12), dp(6), dp(12), dp(6));
        b.setBackground(roundBg(bgColor, 7, 0x44FFFFFF, 1));
        return b;
    }

    private void buildSettingsUi(FrameLayout root) {
        settingsBackdrop = new FrameLayout(this);
        settingsBackdrop.setBackgroundColor(0x66000000);
        settingsBackdrop.setVisibility(View.GONE);
        settingsBackdrop.setClickable(true);
        settingsBackdrop.setOnClickListener(v -> closeSettingsMenu());

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(false);
        FrameLayout.LayoutParams slp = new FrameLayout.LayoutParams(
            dp(410), ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER);
        slp.topMargin = dp(10);
        slp.bottomMargin = dp(10);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(roundBg(0xEE141720, 14, 0x66FFFFFF, 1));
        card.setClickable(true);

        LinearLayout headerRow = new LinearLayout(this);
        headerRow.setOrientation(LinearLayout.HORIZONTAL);
        headerRow.setGravity(Gravity.CENTER_VERTICAL);
        headerRow.setPadding(0, 0, 0, dp(8));

        TextView title = new TextView(this);
        title.setText("Graphics & Display");
        title.setTextColor(Color.WHITE);
        title.setTextSize(17f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        headerRow.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        Button controlsBtn = makeSmallBtn("Controls", 0xFF0277BD);
        controlsBtn.setOnClickListener(v -> openControlsMenu());
        headerRow.addView(controlsBtn);

        Button cheatsBtn = makeSmallBtn("Cheats", 0xFF7B1FA2);
        LinearLayout.LayoutParams chlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        chlp.leftMargin = dp(6);
        cheatsBtn.setOnClickListener(v -> openCheatsMenu());
        headerRow.addView(cheatsBtn, chlp);
        card.addView(headerRow);

        fpsCheckBox = new CheckBox(this);
        fpsCheckBox.setText("  Show FPS Counter");
        fpsCheckBox.setTextColor(Color.WHITE);
        fpsCheckBox.setTextSize(13.5f);
        fpsCheckBox.setChecked(showFps);
        fpsCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            showFps = checked;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_SHOW_FPS, showFps).apply();
            updateFpsVisibility();
        });
        card.addView(fpsCheckBox);

        card.addView(makeSectionLabel("Vulkan Shader Cache & Async Compiler (Live):"));
        asyncShadersCheckBox = new CheckBox(this);
        asyncShadersCheckBox.setText("  Async Shader Compilation (Eliminates combat stutters)");
        asyncShadersCheckBox.setTextColor(Color.WHITE);
        asyncShadersCheckBox.setTextSize(13f);
        asyncShadersCheckBox.setChecked(asyncShaders);
        asyncShadersCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            asyncShaders = checked;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_ASYNC_SHADERS, asyncShaders).apply();
            try { nativeSetShaderOptions(asyncShaders); } catch (Throwable ignored) {}
        });
        card.addView(asyncShadersCheckBox);

        LinearLayout shCacheRow = new LinearLayout(this);
        shCacheRow.setOrientation(LinearLayout.HORIZONTAL);
        shCacheRow.setGravity(Gravity.CENTER_VERTICAL);
        shaderCacheInfoText = new TextView(this);
        shaderCacheInfoText.setText("Vulkan Shader Cache: Ready (auto-saved)");
        shaderCacheInfoText.setTextColor(0xFF81D4FA);
        shaderCacheInfoText.setTextSize(11.5f);
        LinearLayout.LayoutParams sclp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        shCacheRow.addView(shaderCacheInfoText, sclp);

        Button clearCacheBtn = makeSmallBtn("Clear Cache", 0xFF6D4C41);
        clearCacheBtn.setOnClickListener(v -> {
            try { nativeClearShaderCache(); } catch (Throwable ignored) {}
            shaderCacheInfoText.setText("Vulkan Shader Cache: Cleared (rebuilds next run)");
            Toast.makeText(this, "Vulkan shader cache cleared", Toast.LENGTH_SHORT).show();
        });
        shCacheRow.addView(clearCacheBtn);
        LinearLayout.LayoutParams scrlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        scrlp.topMargin = dp(4);
        scrlp.bottomMargin = dp(4);
        card.addView(shCacheRow, scrlp);

        card.addView(makeSectionLabel("Quick Performance Presets:"));
        LinearLayout preRow = new LinearLayout(this);
        preRow.setOrientation(LinearLayout.HORIZONTAL);
        Button preLow = makeSmallBtn("Low-End", 0xFF37474F);
        Button preBal = makeSmallBtn("Balanced", 0xFF37474F);
        Button preHigh = makeSmallBtn("High", 0xFF37474F);
        preLow.setOnClickListener(v -> applyPerformancePreset(0));
        preBal.setOnClickListener(v -> applyPerformancePreset(1));
        preHigh.setOnClickListener(v -> applyPerformancePreset(2));
        LinearLayout.LayoutParams plp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams plp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams plp3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        plp2.leftMargin = dp(5);
        plp3.leftMargin = dp(5);
        preRow.addView(preLow, plp1);
        preRow.addView(preBal, plp2);
        preRow.addView(preHigh, plp3);
        card.addView(preRow);

        card.addView(makeSectionLabel("Internal Resolution (Restart to apply):"));
        LinearLayout resRow1 = new LinearLayout(this);
        resRow1.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout resRow2 = new LinearLayout(this);
        resRow2.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < RES_VALUES.length; i++) {
            final int val = RES_VALUES[i];
            Button b = makeSmallBtn(RES_LABELS[i], 0xFF2B3242);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i % 4 > 0) blp.leftMargin = dp(5);
            b.setOnClickListener(v -> {
                resCapH = val;
                saveAndPushGraphics();
            });
            resBtns[i] = b;
            (i < 4 ? resRow1 : resRow2).addView(b, blp);
        }
        card.addView(resRow1);
        LinearLayout.LayoutParams r2lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        r2lp.topMargin = dp(5);
        card.addView(resRow2, r2lp);

        card.addView(makeSectionLabel("Shadow Resolution (Restart to apply):"));
        LinearLayout shRow = new LinearLayout(this);
        shRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < SHADOW_VALUES.length; i++) {
            final int val = SHADOW_VALUES[i];
            Button b = makeSmallBtn(SHADOW_LABELS[i], 0xFF2B3242);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = dp(5);
            b.setOnClickListener(v -> {
                shadowMax = val;
                saveAndPushGraphics();
            });
            shadowBtns[i] = b;
            shRow.addView(b, blp);
        }
        card.addView(shRow);

        card.addView(makeSectionLabel("FPS Limiter (Live):"));
        LinearLayout fpsRow = new LinearLayout(this);
        fpsRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < FPS_VALUES.length; i++) {
            final int val = FPS_VALUES[i];
            Button b = makeSmallBtn(FPS_LABELS[i], 0xFF2B3242);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = dp(5);
            b.setOnClickListener(v -> {
                fpsCap = val;
                saveAndPushGraphics();
            });
            fpsBtns[i] = b;
            fpsRow.addView(b, blp);
        }
        card.addView(fpsRow);

        card.addView(makeSectionLabel("Anisotropic Filtering (Live):"));
        LinearLayout anisoRow = new LinearLayout(this);
        anisoRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < ANISO_VALUES.length; i++) {
            final int val = ANISO_VALUES[i];
            Button b = makeSmallBtn(ANISO_LABELS[i], 0xFF2B3242);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = dp(5);
            b.setOnClickListener(v -> {
                gfxAniso = val;
                saveAndPushGraphics();
            });
            anisoBtns[i] = b;
            anisoRow.addView(b, blp);
        }
        card.addView(anisoRow);

        card.addView(makeSectionLabel("Screen Aspect (Live — Use WIDE 16:9 in DMC4 SE Options):"));
        LinearLayout scrRow = new LinearLayout(this);
        scrRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < SCREEN_VALUES.length; i++) {
            final int val = SCREEN_VALUES[i];
            Button b = makeSmallBtn(SCREEN_LABELS[i], 0xFF2B3242);
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = dp(5);
            b.setOnClickListener(v -> {
                screenMode = val;
                saveAndPushGraphics();
            });
            screenBtns[i] = b;
            scrRow.addView(b, blp);
        }
        card.addView(scrRow);

        card.addView(makeSectionLabel("Upscaling Filter (Live):"));
        LinearLayout upRow = new LinearLayout(this);
        upRow.setOrientation(LinearLayout.HORIZONTAL);
        linearBtn = makeSmallBtn("Smooth (Linear)", 0xFF2B3242);
        nearestBtn = makeSmallBtn("Sharp (Nearest)", 0xFF2B3242);
        linearBtn.setOnClickListener(v -> { gfxNearest = false; saveAndPushGraphics(); });
        nearestBtn.setOnClickListener(v -> { gfxNearest = true; saveAndPushGraphics(); });
        LinearLayout.LayoutParams ulp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams ulp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        ulp2.leftMargin = dp(6);
        upRow.addView(linearBtn, ulp1);
        upRow.addView(nearestBtn, ulp2);
        card.addView(upRow);

        card.addView(makeSectionLabel("Post-FX Boosters (Live — More FPS):"));
        fxaaCheckBox = new CheckBox(this);
        fxaaCheckBox.setText("  Skip Post-AA / FXAA (Big FPS boost)");
        fxaaCheckBox.setTextColor(Color.WHITE);
        fxaaCheckBox.setTextSize(13f);
        fxaaCheckBox.setChecked(skipFxaa);
        fxaaCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            skipFxaa = checked;
            saveAndPushGraphics();
        });
        card.addView(fxaaCheckBox);

        grainCheckBox = new CheckBox(this);
        grainCheckBox.setText("  Disable Film Grain / TV Noise");
        grainCheckBox.setTextColor(Color.WHITE);
        grainCheckBox.setTextSize(13f);
        grainCheckBox.setChecked(skipGrain);
        grainCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            skipGrain = checked;
            saveAndPushGraphics();
        });
        card.addView(grainCheckBox);

        bloomCheckBox = new CheckBox(this);
        bloomCheckBox.setText("  Disable Bloom Glow");
        bloomCheckBox.setTextColor(Color.WHITE);
        bloomCheckBox.setTextSize(13f);
        bloomCheckBox.setChecked(skipBloom);
        bloomCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            skipBloom = checked;
            saveAndPushGraphics();
        });
        card.addView(bloomCheckBox);

        shBlurCheckBox = new CheckBox(this);
        shBlurCheckBox.setText("  Skip Shadow Map Blur (Crisp shadows, big FPS boost)");
        shBlurCheckBox.setTextColor(Color.WHITE);
        shBlurCheckBox.setTextSize(13f);
        shBlurCheckBox.setChecked(skipShadowBlur);
        shBlurCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            skipShadowBlur = checked;
            saveAndPushGraphics();
        });
        card.addView(shBlurCheckBox);

        halfShCheckBox = new CheckBox(this);
        halfShCheckBox.setText("  Half-Rate Dynamic Shadows (Update every 2nd frame)");
        halfShCheckBox.setTextColor(Color.WHITE);
        halfShCheckBox.setTextSize(13f);
        halfShCheckBox.setChecked(halfRateShadows);
        halfShCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            halfRateShadows = checked;
            saveAndPushGraphics();
        });
        card.addView(halfShCheckBox);

        halfTexCheckBox = new CheckBox(this);
        halfTexCheckBox.setText("  Half-Res 3D Textures (75% less Mali RAM, UI/BGs sharp)");
        halfTexCheckBox.setTextColor(Color.WHITE);
        halfTexCheckBox.setTextSize(13f);
        halfTexCheckBox.setChecked(halfResTex);
        halfTexCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            halfResTex = checked;
            saveAndPushGraphics();
        });
        card.addView(halfTexCheckBox);

        gfxNoteText = new TextView(this);
        gfxNoteText.setTextSize(11f);
        gfxNoteText.setPadding(0, dp(4), 0, dp(4));
        card.addView(gfxNoteText);

        restartBtn = makeSmallBtn("Apply & Restart App", 0xFFE65100);
        restartBtn.setOnClickListener(v -> restartApp());
        restartBtn.setVisibility(View.GONE);
        LinearLayout.LayoutParams rblp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rblp.topMargin = dp(4);
        card.addView(restartBtn, rblp);
        refreshGraphicsUi();

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(14);

        Button moveBtn = makeSmallBtn("Controls Menu", 0xFF0277BD);
        moveBtn.setOnClickListener(v -> openControlsMenu());
        btnRow.addView(moveBtn);

        Button folderBtn = makeSmallBtn("Folder", 0xFF455A64);
        LinearLayout.LayoutParams flp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        flp.leftMargin = dp(6);
        folderBtn.setOnClickListener(v -> {
            changingFolder = true;
            closeSettingsMenu();
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            startActivityForResult(i, REQ_TREE);
        });
        btnRow.addView(folderBtn, flp);

        Button closeBtn = makeSmallBtn("Close", 0xFF2E7D32);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = dp(6);
        closeBtn.setOnClickListener(v -> closeSettingsMenu());
        btnRow.addView(closeBtn, clp);

        card.addView(btnRow, rowLp);
        scroll.addView(card);
        settingsBackdrop.addView(scroll, slp);
        root.addView(settingsBackdrop, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void buildControlsUi(FrameLayout root) {
        controlsBackdrop = new FrameLayout(this);
        controlsBackdrop.setBackgroundColor(0x66000000);
        controlsBackdrop.setVisibility(View.GONE);
        controlsBackdrop.setClickable(true);
        controlsBackdrop.setOnClickListener(v -> closeControlsMenu());

        ScrollView scroll = new ScrollView(this);
        scroll.setVerticalScrollBarEnabled(true);
        FrameLayout.LayoutParams slp = new FrameLayout.LayoutParams(dp(430), ViewGroup.LayoutParams.WRAP_CONTENT);
        slp.gravity = Gravity.CENTER;
        slp.topMargin = dp(14);
        slp.bottomMargin = dp(14);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(roundBg(0xEE141720, 14, 0x664FC3F7, 1));
        card.setClickable(true);

        TextView title = new TextView(this);
        title.setText("Controls & DMC4 Action Layout");
        title.setTextColor(0xFF81D4FA);
        title.setTextSize(17f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setPadding(0, 0, 0, dp(4));
        card.addView(title);

        card.addView(makeSectionLabel("Control Style (Separate Saved Layout):"));
        LinearLayout styleRow = new LinearLayout(this);
        styleRow.setOrientation(LinearLayout.HORIZONTAL);
        styleClassicBtn = makeSmallBtn("Classic (Xbox)", 0xFF2B3242);
        styleModernBtn  = makeSmallBtn("Modern (Action Icons)", 0xFF2B3242);
        styleClassicBtn.setOnClickListener(v -> setControlStyle(0));
        styleModernBtn.setOnClickListener(v -> setControlStyle(1));
        LinearLayout.LayoutParams sLp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams sLp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.15f);
        sLp2.leftMargin = dp(6);
        styleRow.addView(styleClassicBtn, sLp1);
        styleRow.addView(styleModernBtn, sLp2);
        card.addView(styleRow);

        styleModeNote = new TextView(this);
        styleModeNote.setTextColor(0xFFB0BEC5);
        styleModeNote.setTextSize(11f);
        styleModeNote.setPadding(0, dp(4), 0, dp(4));
        card.addView(styleModeNote);

        card.addView(makeSectionLabel("Lock-On / Target Method (2-Thumb Helpers):"));
        LinearLayout aimRow = new LinearLayout(this);
        aimRow.setOrientation(LinearLayout.HORIZONTAL);
        aimTradBtn   = makeSmallBtn("Hold Lock", 0xFF2B3242);
        aimToggleBtn = makeSmallBtn("Toggle Lock", 0xFF2B3242);
        aimSlideBtn  = makeSmallBtn("Slide Lock->Atk", 0xFF2B3242);
        aimTradBtn.setOnClickListener(v -> setAimMode(0));
        aimToggleBtn.setOnClickListener(v -> setAimMode(1));
        aimSlideBtn.setOnClickListener(v -> setAimMode(2));
        LinearLayout.LayoutParams aLp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams aLp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams aLp3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.15f);
        aLp2.leftMargin = dp(5);
        aLp3.leftMargin = dp(5);
        aimRow.addView(aimTradBtn, aLp1);
        aimRow.addView(aimToggleBtn, aLp2);
        aimRow.addView(aimSlideBtn, aLp3);
        card.addView(aimRow);

        aimModeNote = new TextView(this);
        aimModeNote.setTextColor(0xFFB0BEC5);
        aimModeNote.setTextSize(11f);
        aimModeNote.setPadding(0, dp(4), 0, dp(4));
        card.addView(aimModeNote);

        quickFireCheckBox = new CheckBox(this);
        quickFireCheckBox.setText("  Show Quick-Fire (FIRE) Combo Button");
        quickFireCheckBox.setTextColor(Color.WHITE);
        quickFireCheckBox.setTextSize(13f);
        quickFireCheckBox.setChecked(showQuickFire);
        quickFireCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            showQuickFire = checked;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_QUICK_FIRE, showQuickFire).apply();
            touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
            refreshControlsUi();
        });
        card.addView(quickFireCheckBox);

        qfConfigRow = new LinearLayout(this);
        qfConfigRow.setOrientation(LinearLayout.HORIZONTAL);
        qfConfigRow.setGravity(Gravity.CENTER_VERTICAL);
        qfConfigRow.setPadding(dp(8), dp(2), 0, dp(4));
        TextView qfAimLbl = new TextView(this);
        qfAimLbl.setText("Aim:");
        qfAimLbl.setTextColor(0xFFCCCCCC);
        qfAimLbl.setTextSize(12f);
        qfConfigRow.addView(qfAimLbl);
        qfAimRbBtn = makeSmallBtn("RB", 0xFF2B3242);
        qfAimRtBtn = makeSmallBtn("RT", 0xFF2B3242);
        qfAimRbBtn.setOnClickListener(v -> {
            qfAimRt = false;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_QF_AIM_RT, false).apply();
            touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
            refreshControlsUi();
        });
        qfAimRtBtn.setOnClickListener(v -> {
            qfAimRt = true;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_QF_AIM_RT, true).apply();
            touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
            refreshControlsUi();
        });
        LinearLayout.LayoutParams qLp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        qLp.leftMargin = dp(5);
        qfConfigRow.addView(qfAimRbBtn, qLp);
        qfConfigRow.addView(qfAimRtBtn, qLp);

        TextView qfFireLbl = new TextView(this);
        qfFireLbl.setText("   Shoot:");
        qfFireLbl.setTextColor(0xFFCCCCCC);
        qfFireLbl.setTextSize(12f);
        qfConfigRow.addView(qfFireLbl);
        qfBtnABtn = makeSmallBtn("A", 0xFF2B3242);
        qfBtnXBtn = makeSmallBtn("X", 0xFF2B3242);
        qfBtnABtn.setOnClickListener(v -> {
            qfBtnX = false;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_QF_BTN_X, false).apply();
            touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
            refreshControlsUi();
        });
        qfBtnXBtn.setOnClickListener(v -> {
            qfBtnX = true;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_QF_BTN_X, true).apply();
            touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
            refreshControlsUi();
        });
        qfConfigRow.addView(qfBtnABtn, qLp);
        qfConfigRow.addView(qfBtnXBtn, qLp);
        card.addView(qfConfigRow);

        card.addView(makeSectionLabel("Left Stick & Input:"));
        LinearLayout lsRow = new LinearLayout(this);
        lsRow.setOrientation(LinearLayout.HORIZONTAL);
        lsFixedBtn = makeSmallBtn("Fixed Left Stick", 0xFF2B3242);
        lsDynamicBtn = makeSmallBtn("Dynamic Left Stick", 0xFF2B3242);
        lsFixedBtn.setOnClickListener(v -> {
            dynamicLs = false;
            touchView.setDynamicLeftStick(false);
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_DYNAMIC_LS, false).apply();
            refreshControlsUi();
        });
        lsDynamicBtn.setOnClickListener(v -> {
            dynamicLs = true;
            touchView.setDynamicLeftStick(true);
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_DYNAMIC_LS, true).apply();
            refreshControlsUi();
        });
        LinearLayout.LayoutParams lslp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams lslp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lslp2.leftMargin = dp(6);
        lsRow.addView(lsFixedBtn, lslp1);
        lsRow.addView(lsDynamicBtn, lslp2);
        card.addView(lsRow);

        autoHidePadCheckBox = new CheckBox(this);
        autoHidePadCheckBox.setText("  Auto-Hide Touch on Gamepad");
        autoHidePadCheckBox.setTextColor(Color.WHITE);
        autoHidePadCheckBox.setTextSize(13f);
        autoHidePadCheckBox.setChecked(autoHidePad);
        autoHidePadCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            autoHidePad = checked;
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_AUTO_HIDE_PAD, autoHidePad).apply();
        });
        card.addView(autoHidePadCheckBox);

        hapticsCheckBox = new CheckBox(this);
        hapticsCheckBox.setText("  Touch Button Vibration (Haptics)");
        hapticsCheckBox.setTextColor(Color.WHITE);
        hapticsCheckBox.setTextSize(13f);
        hapticsCheckBox.setChecked(touchHaptics);
        hapticsCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            touchHaptics = checked;
            touchView.setHapticsEnabled(touchHaptics);
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(KEY_HAPTICS, touchHaptics).apply();
        });
        card.addView(hapticsCheckBox);

        opacityLabel = new TextView(this);
        opacityLabel.setTextColor(0xFFDDDDDD);
        opacityLabel.setTextSize(13f);
        opacityLabel.setPadding(0, dp(8), 0, dp(2));
        card.addView(opacityLabel);

        opacitySeek = new SeekBar(this);
        opacitySeek.setMax(85); // 15% .. 100%
        opacitySeek.setProgress(Math.round((ctrlOpacity - 0.15f) * 100f));
        opacitySeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                ctrlOpacity = (15 + progress) / 100f;
                opacityLabel.setText("Touch Opacity: " + (15 + progress) + "%");
                touchView.setControlOpacity(ctrlOpacity);
                if (fromUser) {
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit().putFloat(KEY_OPACITY, ctrlOpacity).apply();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        opacityLabel.setText("Touch Opacity: " + Math.round(ctrlOpacity * 100f) + "%");
        card.addView(opacitySeek);

        scaleLabel = new TextView(this);
        scaleLabel.setTextColor(0xFFDDDDDD);
        scaleLabel.setTextSize(13f);
        scaleLabel.setPadding(0, dp(8), 0, dp(2));
        card.addView(scaleLabel);

        scaleSeek = new SeekBar(this);
        scaleSeek.setMax(90); // 60% .. 150%
        scaleSeek.setProgress(Math.round((ctrlScale - 0.60f) * 100f));
        scaleSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                ctrlScale = (60 + progress) / 100f;
                scaleLabel.setText("Touch Size: " + (60 + progress) + "%");
                touchView.setControlScale(ctrlScale);
                if (fromUser) {
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit().putFloat(KEY_SCALE, ctrlScale).apply();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        scaleLabel.setText("Touch Size: " + Math.round(ctrlScale * 100f) + "%");
        card.addView(scaleSeek);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(12);

        Button moveBtn = makeSmallBtn("Move Controls", 0xFF0277BD);
        moveBtn.setOnClickListener(v -> {
            closeControlsMenu();
            setEditMode(true);
        });
        btnRow.addView(moveBtn);

        Button resetBtn = makeSmallBtn("Reset Pad", 0xFF546E7A);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.leftMargin = dp(6);
        resetBtn.setOnClickListener(v -> resetAllControlSettings());
        btnRow.addView(resetBtn, rlp);

        Button backBtn = makeSmallBtn("Back", 0xFF3949AB);
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.leftMargin = dp(6);
        backBtn.setOnClickListener(v -> {
            closeControlsMenu();
            openSettingsMenu();
        });
        btnRow.addView(backBtn, blp);

        Button closeBtn = makeSmallBtn("Close", 0xFF2E7D32);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = dp(6);
        closeBtn.setOnClickListener(v -> closeControlsMenu());
        btnRow.addView(closeBtn, clp);

        card.addView(btnRow, rowLp);
        refreshControlsUi();
        scroll.addView(card);
        controlsBackdrop.addView(scroll, slp);
        root.addView(controlsBackdrop, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void setControlStyle(int style) {
        controlStyle = style;
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(KEY_CTRL_STYLE, controlStyle).apply();
        touchView.setControlStyle(controlStyle);
        refreshControlsUi();
    }

    private void setAimMode(int mode) {
        aimMode = mode;
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(KEY_AIM_MODE, aimMode).apply();
        touchView.setAimOptions(aimMode, showQuickFire, qfAimRt, qfBtnX);
        refreshControlsUi();
    }

    private void refreshControlsUi() {
        styleToggleBtn(styleClassicBtn, controlStyle == 0);
        styleToggleBtn(styleModernBtn, controlStyle == 1);
        if (styleModeNote != null) {
            if (controlStyle == 0) {
                styleModeNote.setText("Classic: standard Xbox A/B/X/Y + LB/RB/LT/RT gamepad layout.");
            } else {
                styleModeNote.setText("Modern: DMC4 action icons (Sword/ATK, Style/Buster, Jump, Gun, Lock-On, Rev, DT) in an ergonomic right-thumb arc.");
            }
        }
        styleToggleBtn(aimTradBtn, aimMode == 0);
        styleToggleBtn(aimToggleBtn, aimMode == 1);
        styleToggleBtn(aimSlideBtn, aimMode == 2);
        if (aimModeNote != null) {
            if (aimMode == 0) {
                aimModeNote.setText("Hold Lock: hold LOCK (RB) while attacking for Stinger/High Time/Dodge.");
            } else if (aimMode == 1) {
                aimModeNote.setText("Toggle Lock: tap LOCK (RB) once to stay locked on during Sword/Style/Jump combos. Tap LOCK again to release.");
            } else {
                aimModeNote.setText("Slide Lock->Atk: hold LOCK (RB), then slide same thumb onto ATK/GUN/JUMP. Lift to release.");
            }
        }
        if (quickFireCheckBox != null && quickFireCheckBox.isChecked() != showQuickFire) {
            quickFireCheckBox.setChecked(showQuickFire);
        }
        if (qfConfigRow != null) {
            qfConfigRow.setVisibility(showQuickFire ? View.VISIBLE : View.GONE);
        }
        styleToggleBtn(qfAimRbBtn, !qfAimRt);
        styleToggleBtn(qfAimRtBtn, qfAimRt);
        styleToggleBtn(qfBtnABtn, !qfBtnX);
        styleToggleBtn(qfBtnXBtn, qfBtnX);
        styleToggleBtn(lsFixedBtn, !dynamicLs);
        styleToggleBtn(lsDynamicBtn, dynamicLs);
    }

    private void openControlsMenu() {
        closeSettingsMenu();
        closeCheatsMenu();
        touchView.clearInputs();
        setEditMode(false);
        refreshControlsUi();
        if (opacitySeek != null) opacitySeek.setProgress(Math.round((ctrlOpacity - 0.15f) * 100f));
        if (scaleSeek != null) scaleSeek.setProgress(Math.round((ctrlScale - 0.60f) * 100f));
        if (controlsBackdrop != null) controlsBackdrop.setVisibility(View.VISIBLE);
    }

    private void closeControlsMenu() {
        if (controlsBackdrop != null) controlsBackdrop.setVisibility(View.GONE);
    }

    private void buildCheatsUi(FrameLayout root) {
        cheatsBackdrop = new FrameLayout(this);
        cheatsBackdrop.setBackgroundColor(0x66000000);
        cheatsBackdrop.setVisibility(View.GONE);
        cheatsBackdrop.setClickable(true);
        cheatsBackdrop.setOnClickListener(v -> closeCheatsMenu());

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(false);
        FrameLayout.LayoutParams slp = new FrameLayout.LayoutParams(
            dp(390), ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER);
        slp.topMargin = dp(10);
        slp.bottomMargin = dp(10);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(roundBg(0xEE181422, 14, 0x88BA68C8, 1));
        card.setClickable(true);

        TextView title = new TextView(this);
        title.setText("Cheats (Live)");
        title.setTextColor(Color.WHITE);
        title.setTextSize(17f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(title);

        TextView sub = new TextView(this);
        sub.setText("Takes effect immediately in-game. Saved automatically.");
        sub.setTextColor(0xFFAAAAAA);
        sub.setTextSize(11.5f);
        sub.setPadding(0, dp(2), 0, dp(10));
        card.addView(sub);

        doorSkipCheckBox = new CheckBox(this);
        doorSkipCheckBox.setText("  Door Skip (Skip door & stair animations)");
        doorSkipCheckBox.setTextColor(Color.WHITE);
        doorSkipCheckBox.setTextSize(13.5f);
        doorSkipCheckBox.setChecked(cheatDoorSkip);
        doorSkipCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            cheatDoorSkip = checked;
            saveAndPushCheats();
        });
        card.addView(doorSkipCheckBox);

        godModeCheckBox = new CheckBox(this);
        godModeCheckBox.setText("  Infinite Health (God Mode & No Poison)");
        godModeCheckBox.setTextColor(Color.WHITE);
        godModeCheckBox.setTextSize(13.5f);
        godModeCheckBox.setChecked(cheatGodMode);
        godModeCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            cheatGodMode = checked;
            saveAndPushCheats();
        });
        card.addView(godModeCheckBox);

        infAmmoCheckBox = new CheckBox(this);
        infAmmoCheckBox.setText("  Infinite Ammo & Defense Items (No Reload)");
        infAmmoCheckBox.setTextColor(Color.WHITE);
        infAmmoCheckBox.setTextSize(13.5f);
        infAmmoCheckBox.setChecked(cheatInfAmmo);
        infAmmoCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            cheatInfAmmo = checked;
            saveAndPushCheats();
        });
        card.addView(infAmmoCheckBox);

        skipIntroCheckBox = new CheckBox(this);
        skipIntroCheckBox.setText("  Skip Startup Intros (Boot straight to Title Screen)");
        skipIntroCheckBox.setTextColor(Color.WHITE);
        skipIntroCheckBox.setTextSize(13.5f);
        skipIntroCheckBox.setChecked(cheatSkipIntro);
        skipIntroCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            cheatSkipIntro = checked;
            saveAndPushCheats();
        });
        card.addView(skipIntroCheckBox);

        infInkCheckBox = new CheckBox(this);
        infInkCheckBox.setText("  Infinite Ink Ribbons (Free Typewriter Saves)");
        infInkCheckBox.setTextColor(Color.WHITE);
        infInkCheckBox.setTextSize(13.5f);
        infInkCheckBox.setChecked(cheatInfInk);
        infInkCheckBox.setOnCheckedChangeListener((btn, checked) -> {
            cheatInfInk = checked;
            saveAndPushCheats();
        });
        card.addView(infInkCheckBox);

        card.addView(makeSectionLabel("Quick Actions (During Gameplay):"));
        LinearLayout actRow = new LinearLayout(this);
        actRow.setOrientation(LinearLayout.HORIZONTAL);
        actRow.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams actRowLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        actRowLp.topMargin = dp(4);

        Button twBtn = makeSmallBtn("Typewriter (Save)", 0xFF6A1B9A);
        twBtn.setOnClickListener(v -> {
            closeCheatsMenu();
            try { nativeTriggerCheatAction(1); } catch (Throwable ignored) {}
        });
        LinearLayout.LayoutParams twLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        actRow.addView(twBtn, twLp);

        Button boxBtn = makeSmallBtn("Open Item Box", 0xFF00695C);
        boxBtn.setOnClickListener(v -> {
            closeCheatsMenu();
            try { nativeTriggerCheatAction(2); } catch (Throwable ignored) {}
        });
        LinearLayout.LayoutParams boxLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        boxLp.leftMargin = dp(8);
        actRow.addView(boxBtn, boxLp);
        card.addView(actRow, actRowLp);

        TextView actNote = new TextView(this);
        actNote.setText("Use during normal gameplay (not mid-cutscene or door transitions).");
        actNote.setTextColor(0xFF999999);
        actNote.setTextSize(10.5f);
        actNote.setPadding(0, dp(4), 0, 0);
        card.addView(actNote);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(14);

        Button resetBtn = makeSmallBtn("Disable All", 0xFF546E7A);
        resetBtn.setOnClickListener(v -> {
            cheatDoorSkip = false;
            cheatGodMode = false;
            cheatInfAmmo = false;
            cheatSkipIntro = false;
            cheatInfInk = false;
            doorSkipCheckBox.setChecked(false);
            godModeCheckBox.setChecked(false);
            infAmmoCheckBox.setChecked(false);
            skipIntroCheckBox.setChecked(false);
            infInkCheckBox.setChecked(false);
            saveAndPushCheats();
        });
        btnRow.addView(resetBtn);

        Button backBtn = makeSmallBtn("Back to Menu", 0xFF3949AB);
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.leftMargin = dp(8);
        backBtn.setOnClickListener(v -> {
            closeCheatsMenu();
            openSettingsMenu();
        });
        btnRow.addView(backBtn, blp);

        Button closeBtn = makeSmallBtn("Close", 0xFF2E7D32);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = dp(8);
        closeBtn.setOnClickListener(v -> closeCheatsMenu());
        btnRow.addView(closeBtn, clp);

        card.addView(btnRow, rowLp);
        scroll.addView(card);
        cheatsBackdrop.addView(scroll, slp);
        root.addView(cheatsBackdrop, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void pushCheats() {
        try {
            nativeSetCheats(cheatDoorSkip, cheatGodMode, cheatInfAmmo, cheatSkipIntro, cheatInfInk);
        } catch (Throwable ignored) {}
    }

    private void saveAndPushCheats() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putBoolean(KEY_CHEAT_DOOR_SKIP, cheatDoorSkip)
            .putBoolean(KEY_CHEAT_GOD_MODE, cheatGodMode)
            .putBoolean(KEY_CHEAT_INF_AMMO, cheatInfAmmo)
            .putBoolean(KEY_CHEAT_SKIP_INTRO, cheatSkipIntro)
            .putBoolean(KEY_CHEAT_INF_INK, cheatInfInk)
            .apply();
        pushCheats();
    }

    private void openCheatsMenu() {
        closeSettingsMenu();
        closeControlsMenu();
        touchView.clearInputs();
        if (doorSkipCheckBox != null) doorSkipCheckBox.setChecked(cheatDoorSkip);
        if (godModeCheckBox != null) godModeCheckBox.setChecked(cheatGodMode);
        if (infAmmoCheckBox != null) infAmmoCheckBox.setChecked(cheatInfAmmo);
        if (skipIntroCheckBox != null) skipIntroCheckBox.setChecked(cheatSkipIntro);
        if (infInkCheckBox != null) infInkCheckBox.setChecked(cheatInfInk);
        if (cheatsBackdrop != null) cheatsBackdrop.setVisibility(View.VISIBLE);
    }

    private void closeCheatsMenu() {
        if (cheatsBackdrop != null) cheatsBackdrop.setVisibility(View.GONE);
    }

    private TextView makeSectionLabel(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(0xFFCCCCCC);
        tv.setTextSize(12.5f);
        tv.setPadding(0, dp(10), 0, dp(4));
        return tv;
    }

    private static boolean inArray(int v, int[] arr) {
        for (int x : arr) if (x == v) return true;
        return false;
    }

    private void applyPerformancePreset(int level) {
        if (level == 0) { // Low-End / Mali / Budget
            resCapH = 480;
            shadowMax = 768;
            fpsCap = 30;
            gfxAniso = 1;
            skipFxaa = true;
            skipGrain = true;
            skipBloom = true;
            skipShadowBlur = true;
            halfRateShadows = true;
            halfResTex = true;
        } else if (level == 1) { // Balanced (Default fidelity)
            resCapH = 720;
            shadowMax = 1536;
            fpsCap = 60;
            gfxAniso = 4;
            skipFxaa = false;
            skipGrain = false;
            skipBloom = false;
            skipShadowBlur = false;
            halfRateShadows = false;
            halfResTex = false;
        } else { // High
            resCapH = 1080;
            shadowMax = 3072;
            fpsCap = 0;
            gfxAniso = 8;
            skipFxaa = false;
            skipGrain = false;
            skipBloom = false;
            skipShadowBlur = false;
            halfRateShadows = false;
            halfResTex = false;
        }
        saveAndPushGraphics();
    }

    private void pushGraphicsOptions() {
        try {
            nativeSetGraphicsOptions(resCapH, shadowMax, fpsCap,
                screenMode, gfxNearest, gfxAniso,
                skipFxaa, skipGrain, skipBloom,
                skipShadowBlur, halfRateShadows, halfResTex);
            nativeSetShaderOptions(asyncShaders);
        } catch (Throwable ignored) {}
    }

    private void saveAndPushGraphics() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putInt(KEY_RES_CAP, resCapH)
            .putInt(KEY_SHADOW_MAX, shadowMax)
            .putInt(KEY_FPS_CAP, fpsCap)
            .putInt(KEY_SCREEN_MODE, screenMode)
            .putBoolean(KEY_NEAREST, gfxNearest)
            .putInt(KEY_ANISO, gfxAniso)
            .putBoolean(KEY_SKIP_FXAA, skipFxaa)
            .putBoolean(KEY_SKIP_GRAIN, skipGrain)
            .putBoolean(KEY_SKIP_BLOOM, skipBloom)
            .putBoolean(KEY_SKIP_SH_BLUR, skipShadowBlur)
            .putBoolean(KEY_HALF_SH, halfRateShadows)
            .putBoolean(KEY_HALF_TEX, halfResTex)
            .apply();
        pushGraphicsOptions();
        refreshGraphicsUi();
    }

    private void restartApp() {
        Intent i = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (i != null) {
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
        }
        finishAffinity();
        System.exit(0);
    }

    private void styleToggleBtn(Button b, boolean selected) {
        if (b == null) return;
        b.setBackground(roundBg(selected ? 0xFF0277BD : 0xFF2B3242, 7,
            selected ? 0xCC81D4FA : 0x44FFFFFF, 1));
    }

    private void refreshGraphicsUi() {
        for (int i = 0; i < RES_VALUES.length; i++) styleToggleBtn(resBtns[i], resCapH == RES_VALUES[i]);
        for (int i = 0; i < SHADOW_VALUES.length; i++) styleToggleBtn(shadowBtns[i], shadowMax == SHADOW_VALUES[i]);
        for (int i = 0; i < FPS_VALUES.length; i++) styleToggleBtn(fpsBtns[i], fpsCap == FPS_VALUES[i]);
        for (int i = 0; i < ANISO_VALUES.length; i++) styleToggleBtn(anisoBtns[i], gfxAniso == ANISO_VALUES[i]);
        for (int i = 0; i < SCREEN_VALUES.length; i++) styleToggleBtn(screenBtns[i], screenMode == SCREEN_VALUES[i]);
        styleToggleBtn(linearBtn, !gfxNearest);
        styleToggleBtn(nearestBtn, gfxNearest);
        styleToggleBtn(lsFixedBtn, !dynamicLs);
        styleToggleBtn(lsDynamicBtn, dynamicLs);
        if (fxaaCheckBox != null && fxaaCheckBox.isChecked() != skipFxaa) fxaaCheckBox.setChecked(skipFxaa);
        if (grainCheckBox != null && grainCheckBox.isChecked() != skipGrain) grainCheckBox.setChecked(skipGrain);
        if (bloomCheckBox != null && bloomCheckBox.isChecked() != skipBloom) bloomCheckBox.setChecked(skipBloom);
        if (shBlurCheckBox != null && shBlurCheckBox.isChecked() != skipShadowBlur) shBlurCheckBox.setChecked(skipShadowBlur);
        if (halfShCheckBox != null && halfShCheckBox.isChecked() != halfRateShadows) halfShCheckBox.setChecked(halfRateShadows);
        if (halfTexCheckBox != null && halfTexCheckBox.isChecked() != halfResTex) halfTexCheckBox.setChecked(halfResTex);
        boolean dirty = launched && (resCapH != bootResCapH || shadowMax != bootShadowMax || halfResTex != bootHalfResTex);
        if (restartBtn != null) restartBtn.setVisibility(dirty ? View.VISIBLE : View.GONE);
        if (gfxNoteText != null) {
            if (dirty) {
                gfxNoteText.setText("Tap 'Apply & Restart App' below to apply Resolution / Shadow / Texture changes.");
                gfxNoteText.setTextColor(0xFFFFD54F);
            } else {
                gfxNoteText.setText("Smart = balanced fill, Zoom = zero stretch. Use WIDE in DMC4 SE Display options.");
                gfxNoteText.setTextColor(0xFF9E9E9E);
            }
        }
    }

    private void openSettingsMenu() {
        closeCheatsMenu();
        closeControlsMenu();
        touchView.clearInputs();
        setEditMode(false);
        fpsCheckBox.setChecked(showFps);
        refreshGraphicsUi();
        settingsBackdrop.setVisibility(View.VISIBLE);
    }

    private void closeSettingsMenu() {
        settingsBackdrop.setVisibility(View.GONE);
    }

    private void setEditMode(boolean on) {
        touchView.setEditMode(on);
        editBar.setVisibility(on ? View.VISIBLE : View.GONE);
    }

    private void resetAllControlSettings() {
        ctrlOpacity = 1.0f;
        ctrlScale = 1.0f;
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putFloat(KEY_OPACITY, ctrlOpacity)
            .putFloat(KEY_SCALE, ctrlScale)
            .apply();
        opacitySeek.setProgress(85);
        scaleSeek.setProgress(40);
        opacityLabel.setText("Touch Opacity: 100%");
        scaleLabel.setText("Touch Size: 100%");
        touchView.resetLayout(ctrlOpacity, ctrlScale);
    }

    private void updateFpsVisibility() {
        if (fpsText == null) return;
        fpsText.setVisibility((showFps && launched) ? View.VISIBLE : View.GONE);
        uiHandler.removeCallbacks(statusPoller);
        if (launched && resumed) uiHandler.post(statusPoller);
    }

    private void showOverlayWhenReady() {
        View decor = getWindow().getDecorView();
        decor.post(() -> {
            if (!isFinishing() && !isDestroyed() && overlayPopup != null && !overlayPopup.isShowing()) {
                try {
                    overlayPopup.showAtLocation(decor, Gravity.NO_GRAVITY, 0, 0);
                } catch (Exception e) {
                    Log.e(TAG, "PopupWindow show failed", e);
                }
            }
        });
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        showOverlayWhenReady();
        if (!launched) refreshSetupState();
        updateFpsVisibility();
    }

    @Override
    protected void onPause() {
        resumed = false;
        uiHandler.removeCallbacks(statusPoller);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        uiHandler.removeCallbacks(statusPoller);
        if (overlayPopup != null && overlayPopup.isShowing()) {
            try { overlayPopup.dismiss(); } catch (Exception ignored) {}
        }
        super.onDestroy();
    }

    private void buildSetupUi() {
        setupPanel = new LinearLayout(this);
        setupPanel.setOrientation(LinearLayout.VERTICAL);
        setupPanel.setGravity(Gravity.CENTER);
        setupPanel.setBackgroundColor(0xF2111216);
        setupPanel.setPadding(64, 36, 64, 36);
        setupPanel.setClickable(true);

        TextView title = new TextView(this);
        title.setText("Resident Evil HD Recomp - Game Folder Setup");
        title.setTextColor(Color.WHITE);
        title.setTextSize(20f);
        title.setGravity(Gravity.CENTER);
        setupPanel.addView(title);

        statusText = new TextView(this);
        statusText.setTextColor(0xFFDDDDDD);
        statusText.setTextSize(14f);
        statusText.setGravity(Gravity.CENTER);
        statusText.setPadding(0, 20, 0, 24);
        setupPanel.addView(statusText);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER);

        permBtn = new Button(this);
        permBtn.setText("1. Grant Storage Access");
        permBtn.setOnClickListener(v -> requestStoragePermission());
        row.addView(permBtn);

        Button pickBtn = new Button(this);
        pickBtn.setText("2. Select Game Folder");
        pickBtn.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            startActivityForResult(i, REQ_TREE);
        });
        row.addView(pickBtn);

        setupPanel.addView(row);
    }

    private boolean hasStorageAccess() {
        if (Build.VERSION.SDK_INT >= 30) return Environment.isExternalStorageManager();
        return true;
    }

    private void requestStoragePermission() {
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                i.setData(Uri.parse("package:" + getPackageName()));
                startActivityForResult(i, REQ_STORAGE);
            } catch (Exception e) {
                startActivityForResult(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION), REQ_STORAGE);
            }
        }
    }

    private String getSavedDir() {
        SharedPreferences sp = getSharedPreferences(PREFS, MODE_PRIVATE);
        String d = sp.getString(KEY_DIR, "");
        if (d.isEmpty()) {
            File ext = getExternalFilesDir(null);
            if (ext != null && isValidDir(ext.getAbsolutePath())) return ext.getAbsolutePath();
        }
        return d;
    }

    private boolean isValidDir(String dir) {
        if (dir == null || dir.isEmpty()) return false;
        File f = new File(dir);
        boolean hasExe = new File(f, "DevilMayCry4SpecialEdition.exe").isFile() || new File(f, "orig.exe").isFile();
        boolean hasNpc = new File(f, "nativeDX10").isDirectory();
        return hasExe && hasNpc;
    }

    private void refreshSetupState() {
        boolean perm = hasStorageAccess();
        String dir = getSavedDir();
        boolean hasBhd  = !dir.isEmpty() && new File(dir, "DevilMayCry4SpecialEdition.exe").isFile();
        boolean hasOrig = !dir.isEmpty() && new File(dir, "orig.exe").isFile();
        boolean hasExe  = hasBhd || hasOrig;
        boolean hasNpc  = !dir.isEmpty() && new File(dir, "nativeDX10").isDirectory();

        permBtn.setVisibility(perm ? View.GONE : View.VISIBLE);

        if (perm && hasExe && hasNpc && prepErrorMsg.isEmpty()) {
            setupPanel.setVisibility(View.GONE);
            touchView.setVisibility(View.VISIBLE);
            if (!launched) {
                launched = true;
                bootResCapH = resCapH;
                bootShadowMax = shadowMax;
                bootHalfResTex = halfResTex;
                pushGraphicsOptions();
                pushCheats();
                Log.i(TAG, "Calling nativeSetGameDir(" + dir + ")");
                nativeSetGameDir(dir);
                updateFpsVisibility();
            }
            return;
        }

        touchView.setVisibility(View.GONE);
        setupPanel.setVisibility(View.VISIBLE);
        StringBuilder sb = new StringBuilder();
        sb.append("Copy DevilMayCry4SpecialEdition.exe and nativeDX10/ from your GOG PC install into one folder on your phone.\n");
        sb.append("Executable unwrap and Vulkan shader conversion happen automatically on first launch (no PC tool needed).\n\n");
        sb.append(perm   ? "[OK] " : "[MISSING] ").append("All Files Access permission\n");
        sb.append("Selected folder: ").append(dir.isEmpty() ? "(none)" : dir).append("\n");
        sb.append(hasExe ? "[OK] " : "[MISSING] ").append(hasOrig && !hasBhd ? "orig.exe\n" : "DevilMayCry4SpecialEdition.exe\n");
        sb.append(hasNpc ? "[OK] " : "[MISSING] ").append("nativeDX10/");
        if (!prepErrorMsg.isEmpty()) {
            sb.append("\n\nERROR: ").append(prepErrorMsg);
            statusText.setTextColor(0xFFFF8A80);
        } else {
            statusText.setTextColor(0xFFDDDDDD);
        }
        statusText.setText(sb.toString());
    }

    private String treeUriToPath(Uri treeUri) {
        try {
            String docId = DocumentsContract.getTreeDocumentId(treeUri);
            String[] parts = docId.split(":", 2);
            String vol = parts[0];
            String rel = parts.length > 1 ? parts[1] : "";
            String base = "primary".equalsIgnoreCase(vol)
                ? Environment.getExternalStorageDirectory().getAbsolutePath()
                : "/storage/" + vol;
            return rel.isEmpty() ? base : (base + "/" + rel);
        } catch (Exception e) {
            return "";
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == REQ_TREE && res == RESULT_OK && data != null && data.getData() != null) {
            String path = treeUriToPath(data.getData());
            if (!path.isEmpty()) {
                prepErrorMsg = "";
                getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString(KEY_DIR, path).apply();
                if (changingFolder && launched) {
                    changingFolder = false;
                    restartApp();
                    return;
                }
            }
        }
        changingFolder = false;
        refreshSetupState();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN |
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
            showOverlayWhenReady();
        }
    }

    private static float clamp(float v, float lo, float hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    private static final class Btn {
        final String key;
        final String label;
        final int mask;
        final int special; // 0=normal, 1=LT, 2=RT, 3=HIDE, 4=MENU
        final int accent;
        final boolean pill;
        final float rxFactor, ryFactor; // base size relative to fw/fh (pill) or fh (circle)
        float nx, ny; // normalized center (0..1)
        float cx, cy, rx, ry;
        boolean pressed;

        Btn(String key, String label, int mask, int special, int accent, boolean pill,
            float rxFactor, float ryFactor) {
            this.key = key;
            this.label = label;
            this.mask = mask;
            this.special = special;
            this.accent = accent;
            this.pill = pill;
            this.rxFactor = rxFactor;
            this.ryFactor = ryFactor;
        }

        boolean hit(float x, float y) {
            if (pill) return Math.abs(x - cx) <= rx && Math.abs(y - cy) <= ry;
            float dx = x - cx, dy = y - cy;
            return dx * dx + dy * dy <= rx * rx * 1.25f;
        }
    }

    private static final class TouchOverlayView extends View {
        private final SharedPreferences prefs;
        private final Runnable onMenuClick;
        private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint iconPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path iconPath = new Path();
        private final RectF rf = new RectF();
        private int controlStyle = 0; // 0=Classic (Xbox), 1=Modern (DMC4 Action Icons)

        private final Btn[] btns = new Btn[] {
            new Btn("lt",    "LT",    0,      1, 0xFFCCCCCC, true,  0.052f,        0.048f),
            new Btn("lb",    "LB",    0x0100, 0, 0xFFCCCCCC, true,  0.052f,        0.048f),
            new Btn("rb",    "RB",    0x0200, 0, 0xFFCCCCCC, true,  0.052f,        0.048f),
            new Btn("rt",    "RT",    0,      2, 0xFFCCCCCC, true,  0.052f,        0.048f),
            new Btn("back",  "BACK",  0x0020, 0, 0xFFCCCCCC, true,  0.052f*0.85f,  0.048f*0.75f),
            new Btn("hide",  "HIDE",  0,      3, 0xFFAAAAAA, true,  0.052f*0.70f,  0.048f*0.70f),
            new Btn("menu",  "MENU",  0,      4, 0xFF80CBC4, true,  0.052f*0.72f,  0.048f*0.70f),
            new Btn("start", "START", 0x0010, 0, 0xFFCCCCCC, true,  0.052f*0.85f,  0.048f*0.75f),
            new Btn("l3",    "L3",    0x0040, 0, 0xFFCCCCCC, true,  0.052f*0.70f,  0.048f*0.75f),
            new Btn("r3",    "R3",    0x0080, 0, 0xFFCCCCCC, true,  0.052f*0.70f,  0.048f*0.75f),
            new Btn("a",     "A",     0x1000, 0, 0xFF4CAF50, false, 0.068f,        0.068f),
            new Btn("b",     "B",     0x2000, 0, 0xFFF44336, false, 0.068f,        0.068f),
            new Btn("x",     "X",     0x4000, 0, 0xFF2196F3, false, 0.068f,        0.068f),
            new Btn("y",     "Y",     0x8000, 0, 0xFFFFC107, false, 0.068f,        0.068f),
            new Btn("fire",  "FIRE",  0,      5, 0xFFFF5722, false, 0.064f,        0.064f),
        };

        private float viewW, viewH;
        private boolean layoutLoaded = false;
        private float lsNx, lsNy, rsNx, rsNy, dpNx, dpNy;
        private float lsX, lsY, lsR, rsX, rsY, rsR, dpX, dpY, dpR;
        private int lsPid = -1, rsPid = -1, dpadMask = 0;
        private float lsValX, lsValY, rsValX, rsValY;
        private boolean hidden = false;
        private boolean editMode = false;
        private boolean haptics = false;
        private boolean dynamicLs = true;
        private int aimMode = 0; // 0=Traditional, 1=Toggle Aim, 2=Slide Aim->Fire
        private boolean showQuickFire = false;
        private boolean qfAimRt = false;
        private boolean qfBtnX = false;
        private int aimLockKind = 0;  // 0=off, 1=RB locked, 2=RT locked (Toggle Aim)
        private int slideAimPid = -1; // active pointer holding Aim during Slide Aim->Fire
        private int slideAimKind = 0; // 1=RB, 2=RT
        private float dynLsX, dynLsY;
        private float opacity = 1.0f;
        private float scale = 1.0f;

        // Drag state for Edit Mode: -1=none, -2=LS, -3=RS, -4=DPAD, >=0=btns[i]
        private int dragTarget = -1;
        private int dragPid = -1;
        private float dragOffX, dragOffY;

        TouchOverlayView(Context ctx, SharedPreferences prefs, Runnable onMenuClick) {
            super(ctx);
            this.prefs = prefs;
            this.onMenuClick = onMenuClick;
            stroke.setStyle(Paint.Style.STROKE);
            text.setTextAlign(Paint.Align.CENTER);
            text.setFakeBoldText(true);
            iconPaint.setStyle(Paint.Style.STROKE);
            iconPaint.setStrokeCap(Paint.Cap.ROUND);
            iconPaint.setStrokeJoin(Paint.Join.ROUND);
        }

        void setControlStyle(int style) {
            if (controlStyle == style && layoutLoaded) return;
            controlStyle = style;
            if (viewW > 0 && viewH > 0) {
                loadSavedPositions(viewW, viewH);
                applyLayout();
            }
            invalidate();
        }

        private String posPrefix() {
            return controlStyle == 1 ? "pos_m_" : "pos_";
        }

        void setControlOpacity(float op) {
            opacity = clamp(op, 0.15f, 1.0f);
            invalidate();
        }

        void setControlScale(float sc) {
            scale = clamp(sc, 0.60f, 1.50f);
            applyLayout();
            invalidate();
        }

        void setHapticsEnabled(boolean on) {
            haptics = on;
        }

        void setDynamicLeftStick(boolean on) {
            if (dynamicLs == on) return;
            dynamicLs = on;
            if (lsPid != -1) {
                lsPid = -1;
                lsValX = lsValY = 0;
                pushState();
            }
            invalidate();
        }

        void setAimOptions(int mode, boolean quickFire, boolean aimRt, boolean btnX) {
            aimMode = mode;
            showQuickFire = quickFire;
            qfAimRt = aimRt;
            qfBtnX = btnX;
            if (aimMode != 1) aimLockKind = 0;
            if (aimMode != 2) { slideAimPid = -1; slideAimKind = 0; }
            pushState();
            invalidate();
        }

        void setHidden(boolean hide) {
            if (hidden == hide) return;
            hidden = hide;
            if (hidden) clearInputs();
            else invalidate();
        }

        void setEditMode(boolean on) {
            editMode = on;
            dragTarget = -1;
            dragPid = -1;
            if (on) {
                hidden = false;
                clearInputs();
            }
            invalidate();
        }

        void clearInputs() {
            lsPid = rsPid = -1;
            lsValX = lsValY = rsValX = rsValY = 0;
            dpadMask = 0;
            aimLockKind = 0;
            slideAimPid = -1;
            slideAimKind = 0;
            for (Btn b : btns) b.pressed = false;
            pushState();
            invalidate();
        }

        void resetLayout(float newOpacity, float newScale) {
            opacity = clamp(newOpacity, 0.15f, 1.0f);
            scale = clamp(newScale, 0.60f, 1.50f);
            String pfx = posPrefix();
            SharedPreferences.Editor ed = prefs.edit();
            ed.remove(pfx + "ls_x").remove(pfx + "ls_y")
              .remove(pfx + "rs_x").remove(pfx + "rs_y")
              .remove(pfx + "dp_x").remove(pfx + "dp_y");
            for (Btn b : btns) {
                ed.remove(pfx + "b_" + b.key + "_x").remove(pfx + "b_" + b.key + "_y");
            }
            ed.apply();
            setDefaultNormalized(viewW > 0 ? viewW : 1920f, viewH > 0 ? viewH : 1080f);
            applyLayout();
            invalidate();
        }

        private void setDefaultNormalized(float fw, float fh) {
            if (controlStyle == 1) {
                // DMC4 Modern Action Icons: ergonomic right-thumb combat arc around big ATK (Y) button
                lsNx = 0.13f; lsNy = 0.62f;
                dpNx = 0.27f; dpNy = 0.80f;
                rsNx = 0.63f; rsNy = 0.68f;
                btns[0].nx = 0.085f; btns[0].ny = 0.24f; // LT -> REV (Exceed)
                btns[1].nx = 0.185f; btns[1].ny = 0.16f; // LB -> DT (Devil Trigger)
                btns[2].nx = 0.935f; btns[2].ny = 0.50f; // RB -> LOCK (Target)
                btns[3].nx = 0.935f; btns[3].ny = 0.28f; // RT -> SWAP (Switch)
                btns[4].nx = 0.36f;  btns[4].ny = 0.085f; // BACK -> TAUNT
                btns[5].nx = 0.455f; btns[5].ny = 0.085f; // HIDE
                btns[6].nx = 0.545f; btns[6].ny = 0.085f; // MENU
                btns[7].nx = 0.64f;  btns[7].ny = 0.085f; // START -> PAUSE
                btns[8].nx = 0.065f; btns[8].ny = 0.89f; // L3
                btns[9].nx = 0.63f;  btns[9].ny = 0.89f; // R3 -> CAM Reset
                btns[10].nx = 0.765f; btns[10].ny = 0.84f; // A -> JUMP
                btns[11].nx = 0.745f; btns[11].ny = 0.62f; // B -> STYLE / BUSTER
                btns[12].nx = 0.835f; btns[12].ny = 0.48f; // X -> GUN
                btns[13].nx = 0.875f; btns[13].ny = 0.73f; // Y -> ATK (Big Primary Sword)
                btns[14].nx = 0.745f; btns[14].ny = 0.42f; // FIRE (Lock+Atk combo)
                return;
            }
            lsNx = 0.13f; lsNy = 0.56f;
            dpNx = 0.29f; dpNy = 0.77f;
            rsNx = 0.71f; rsNy = 0.77f;
            float abX = 0.87f, abY = 0.56f;
            float spX = (0.125f * fh) / (fw > 0 ? fw : 1920f);
            float spY = 0.125f;
            btns[0].nx = 0.08f;  btns[0].ny = 0.12f; // LT
            btns[1].nx = 0.20f;  btns[1].ny = 0.12f; // LB
            btns[2].nx = 0.80f;  btns[2].ny = 0.12f; // RB
            btns[3].nx = 0.92f;  btns[3].ny = 0.12f; // RT
            btns[4].nx = 0.36f;  btns[4].ny = 0.09f; // BACK
            btns[5].nx = 0.455f; btns[5].ny = 0.09f; // HIDE
            btns[6].nx = 0.545f; btns[6].ny = 0.09f; // MENU
            btns[7].nx = 0.64f;  btns[7].ny = 0.09f; // START
            btns[8].nx = 0.07f;  btns[8].ny = 0.89f; // L3
            btns[9].nx = 0.93f;  btns[9].ny = 0.89f; // R3
            btns[10].nx = abX;       btns[10].ny = abY + spY; // A
            btns[11].nx = abX + spX; btns[11].ny = abY;       // B
            btns[12].nx = abX - spX; btns[12].ny = abY;       // X
            btns[13].nx = abX;       btns[13].ny = abY - spY; // Y
            btns[14].nx = abX - spX * 1.15f; btns[14].ny = abY - spY * 1.15f; // FIRE (Quick-Fire)
        }

        private void loadSavedPositions(float fw, float fh) {
            setDefaultNormalized(fw, fh);
            String pfx = posPrefix();
            lsNx = prefs.getFloat(pfx + "ls_x", lsNx);
            lsNy = prefs.getFloat(pfx + "ls_y", lsNy);
            rsNx = prefs.getFloat(pfx + "rs_x", rsNx);
            rsNy = prefs.getFloat(pfx + "rs_y", rsNy);
            dpNx = prefs.getFloat(pfx + "dp_x", dpNx);
            dpNy = prefs.getFloat(pfx + "dp_y", dpNy);
            for (Btn b : btns) {
                b.nx = prefs.getFloat(pfx + "b_" + b.key + "_x", b.nx);
                b.ny = prefs.getFloat(pfx + "b_" + b.key + "_y", b.ny);
            }
            layoutLoaded = true;
        }

        private void savePositions() {
            String pfx = posPrefix();
            SharedPreferences.Editor ed = prefs.edit();
            ed.putFloat(pfx + "ls_x", lsNx).putFloat(pfx + "ls_y", lsNy);
            ed.putFloat(pfx + "rs_x", rsNx).putFloat(pfx + "rs_y", rsNy);
            ed.putFloat(pfx + "dp_x", dpNx).putFloat(pfx + "dp_y", dpNy);
            for (Btn b : btns) {
                ed.putFloat(pfx + "b_" + b.key + "_x", b.nx);
                ed.putFloat(pfx + "b_" + b.key + "_y", b.ny);
            }
            ed.apply();
        }

        private boolean isModernCircle(int i) {
            // In Modern Action Icons mode, LT/LB/RB/RT/R3 and face buttons are circular action icons
            return controlStyle == 1 && (i <= 3 || i == 9 || i >= 10);
        }

        private void applyLayout() {
            if (viewW <= 0 || viewH <= 0) return;
            lsR = 0.145f * viewH * scale;
            dpR = (controlStyle == 1 ? 0.105f : 0.120f) * viewH * scale;
            rsR = (controlStyle == 1 ? 0.105f : 0.115f) * viewH * scale;
            lsX = clamp(lsNx * viewW, lsR * 0.5f, viewW - lsR * 0.5f);
            lsY = clamp(lsNy * viewH, lsR * 0.5f, viewH - lsR * 0.5f);
            dpX = clamp(dpNx * viewW, dpR * 0.5f, viewW - dpR * 0.5f);
            dpY = clamp(dpNy * viewH, dpR * 0.5f, viewH - dpR * 0.5f);
            rsX = clamp(rsNx * viewW, rsR * 0.5f, viewW - rsR * 0.5f);
            rsY = clamp(rsNy * viewH, rsR * 0.5f, viewH - rsR * 0.5f);
            for (int i = 0; i < btns.length; i++) {
                Btn b = btns[i];
                if (isModernCircle(i)) {
                    float mult = 0.068f;
                    if (i == 13) mult = 0.094f;      // Y -> Big primary ATK (Sword)
                    else if (i == 10 || i == 11 || i == 12) mult = 0.070f; // JUMP, STYLE, GUN
                    else if (i == 2) mult = 0.068f;  // RB -> LOCK (Target)
                    else if (i == 0 || i == 1 || i == 3) mult = 0.060f; // REV, DT, SWAP
                    else if (i == 9) mult = 0.050f;  // R3 -> CAM
                    else if (i == 14) mult = 0.062f; // FIRE combo
                    float r = mult * viewH * scale;
                    b.rx = r;
                    b.ry = r;
                } else if (b.pill) {
                    b.rx = b.rxFactor * viewW * scale;
                    b.ry = b.ryFactor * viewH * scale;
                } else {
                    float r = b.rxFactor * viewH * scale;
                    b.rx = r;
                    b.ry = r;
                }
                b.cx = clamp(b.nx * viewW, b.rx * 0.5f, viewW - b.rx * 0.5f);
                b.cy = clamp(b.ny * viewH, b.ry * 0.5f, viewH - b.ry * 0.5f);
            }
        }

        @Override
        protected void onSizeChanged(int w, int h, int ow, int oh) {
            viewW = w;
            viewH = h;
            if (!layoutLoaded && w > 0 && h > 0) loadSavedPositions(viewW, viewH);
            applyLayout();
        }

        private void pushState() {
            int mask = dpadMask, lt = 0, rt = 0;
            for (Btn b : btns) {
                if (!b.pressed) continue;
                if (b.special == 1) lt = 255;
                else if (b.special == 2) rt = 255;
                else if (b.special == 5) {
                    if (showQuickFire) {
                        if (qfAimRt) rt = 255; else mask |= 0x0200; // RB
                        mask |= (qfBtnX ? 0x4000 : 0x1000);         // X or A
                    }
                } else if (b.special == 0) mask |= b.mask;
            }
            if (aimMode == 1) {
                if (aimLockKind == 1) mask |= 0x0200; // RB locked
                else if (aimLockKind == 2) rt = 255;  // RT locked
            } else if (aimMode == 2 && slideAimPid != -1) {
                if (slideAimKind == 1) mask |= 0x0200; // RB slide-held
                else if (slideAimKind == 2) rt = 255;  // RT slide-held
            }
            MainActivity.nativeSetTouchState(mask, lt, rt,
                (int)(lsValX * 32767f), (int)(-lsValY * 32767f),
                (int)(rsValX * 32767f), (int)(-rsValY * 32767f));
        }

        private boolean handleEditTouch(MotionEvent e) {
            int act = e.getActionMasked(), idx = e.getActionIndex(), pid = e.getPointerId(idx);
            if (act == MotionEvent.ACTION_DOWN) {
                float x = e.getX(idx), y = e.getY(idx);
                dragTarget = -1;
                for (int i = btns.length - 1; i >= 0; i--) {
                    if (btns[i].special == 5 && !showQuickFire) continue;
                    if (btns[i].hit(x, y)) {
                        dragTarget = i;
                        dragOffX = btns[i].cx - x;
                        dragOffY = btns[i].cy - y;
                        break;
                    }
                }
                if (dragTarget == -1) {
                    if (Math.hypot(x - lsX, y - lsY) <= lsR * 1.15f) {
                        dragTarget = -2; dragOffX = lsX - x; dragOffY = lsY - y;
                    } else if (Math.hypot(x - rsX, y - rsY) <= rsR * 1.15f) {
                        dragTarget = -3; dragOffX = rsX - x; dragOffY = rsY - y;
                    } else if (Math.hypot(x - dpX, y - dpY) <= dpR * 1.15f) {
                        dragTarget = -4; dragOffX = dpX - x; dragOffY = dpY - y;
                    }
                }
                if (dragTarget != -1) dragPid = pid;
                invalidate();
                return true;
            } else if (act == MotionEvent.ACTION_MOVE && dragTarget != -1) {
                int pi = e.findPointerIndex(dragPid);
                if (pi >= 0 && viewW > 0 && viewH > 0) {
                    float nx = clamp((e.getX(pi) + dragOffX) / viewW, 0.03f, 0.97f);
                    float ny = clamp((e.getY(pi) + dragOffY) / viewH, 0.04f, 0.96f);
                    if (dragTarget >= 0) {
                        btns[dragTarget].nx = nx;
                        btns[dragTarget].ny = ny;
                    } else if (dragTarget == -2) {
                        lsNx = nx; lsNy = ny;
                    } else if (dragTarget == -3) {
                        rsNx = nx; rsNy = ny;
                    } else if (dragTarget == -4) {
                        dpNx = nx; dpNy = ny;
                    }
                    applyLayout();
                    invalidate();
                }
                return true;
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                if (dragTarget != -1) {
                    savePositions();
                    dragTarget = -1;
                    dragPid = -1;
                    invalidate();
                }
                return true;
            }
            return true;
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            if (editMode) return handleEditTouch(e);
            int act = e.getActionMasked(), idx = e.getActionIndex(), pid = e.getPointerId(idx);
            if (act == MotionEvent.ACTION_DOWN || act == MotionEvent.ACTION_POINTER_DOWN) {
                float x = e.getX(idx), y = e.getY(idx);
                if (btns[5].hit(x, y)) {
                    hidden = !hidden;
                    if (hidden) clearInputs();
                    else invalidate();
                    return true;
                }
                if (btns[6].hit(x, y)) {
                    if (onMenuClick != null) onMenuClick.run();
                    return true;
                }
                if (hidden) return false;
                if (aimMode == 1) {
                    if (btns[2].hit(x, y)) {
                        aimLockKind = (aimLockKind == 1) ? 0 : 1;
                    } else if (btns[3].hit(x, y)) {
                        aimLockKind = (aimLockKind == 2) ? 0 : 2;
                    } else if (btns[7].hit(x, y)) {
                        // Pressing START (Pause) drops Toggle Lock-On (keep locked during Sword/Style/Jump combos!)
                        aimLockKind = 0;
                    }
                } else if (aimMode == 2 && slideAimPid == -1) {
                    if (btns[2].hit(x, y)) {
                        slideAimPid = pid;
                        slideAimKind = 1;
                    } else if (btns[3].hit(x, y)) {
                        slideAimPid = pid;
                        slideAimKind = 2;
                    }
                }
                if (dynamicLs) {
                    if (rsPid == -1 && Math.hypot(x - rsX, y - rsY) <= rsR * 1.25f) {
                        rsPid = pid;
                    } else if (lsPid == -1 && x < viewW * 0.5f) {
                        boolean hitOther = Math.hypot(x - dpX, y - dpY) <= dpR * 1.25f;
                        if (!hitOther) {
                            for (Btn b : btns) {
                                if (b.special == 5 && !showQuickFire) continue;
                                if (b.special != 3 && b.special != 4 && b.hit(x, y)) {
                                    hitOther = true;
                                    break;
                                }
                            }
                        }
                        if (!hitOther) {
                            dynLsX = x;
                            dynLsY = y;
                            lsPid = pid;
                            lsValX = 0;
                            lsValY = 0;
                        }
                    }
                } else {
                    if (lsPid == -1 && Math.hypot(x - lsX, y - lsY) <= lsR * 1.25f) lsPid = pid;
                    else if (rsPid == -1 && Math.hypot(x - rsX, y - rsY) <= rsR * 1.25f) rsPid = pid;
                }
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_POINTER_UP || act == MotionEvent.ACTION_CANCEL) {
                if (act == MotionEvent.ACTION_CANCEL) {
                    lsPid = rsPid = -1;
                    slideAimPid = -1;
                    slideAimKind = 0;
                } else {
                    if (pid == lsPid) { lsPid = -1; lsValX = lsValY = 0; }
                    if (pid == rsPid) { rsPid = -1; rsValX = rsValY = 0; }
                    if (pid == slideAimPid) { slideAimPid = -1; slideAimKind = 0; }
                }
            }
            if (hidden) return false;
            for (Btn b : btns) b.pressed = false;
            dpadMask = 0;
            int skipIdx = (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_POINTER_UP) ? idx : -1;
            if (act == MotionEvent.ACTION_CANCEL) { lsValX = lsValY = rsValX = rsValY = 0; }
            else {
                for (int i = 0; i < e.getPointerCount(); i++) {
                    if (i == skipIdx) continue;
                    int p = e.getPointerId(i); float x = e.getX(i), y = e.getY(i);
                    if (p == lsPid) {
                        float cx = dynamicLs ? dynLsX : lsX;
                        float cy = dynamicLs ? dynLsY : lsY;
                        float dx = x - cx, dy = y - cy, d = (float)Math.hypot(dx, dy);
                        if (d > lsR) { dx = dx * lsR / d; dy = dy * lsR / d; }
                        lsValX = dx / lsR; lsValY = dy / lsR; continue;
                    }
                    if (p == rsPid) {
                        float dx = x - rsX, dy = y - rsY, d = (float)Math.hypot(dx, dy);
                        if (d > rsR) { dx = dx * rsR / d; dy = dy * rsR / d; }
                        rsValX = dx / rsR; rsValY = dy / rsR; continue;
                    }
                    float ddx = x - dpX, ddy = y - dpY;
                    double dd = Math.hypot(ddx, ddy);
                    if (dd <= dpR * 1.25f && dd >= dpR * 0.20f) {
                        if (ddy < -dpR * 0.28f) dpadMask |= 0x0001;
                        if (ddy >  dpR * 0.28f) dpadMask |= 0x0002;
                        if (ddx < -dpR * 0.28f) dpadMask |= 0x0004;
                        if (ddx >  dpR * 0.28f) dpadMask |= 0x0008;
                        continue;
                    }
                    for (Btn b : btns) {
                        if (b.special == 5 && !showQuickFire) continue;
                        if (b.special != 3 && b.special != 4 && b.hit(x, y)) {
                            if (haptics && (act == MotionEvent.ACTION_DOWN || act == MotionEvent.ACTION_POINTER_DOWN) && i == idx) {
                                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                            }
                            // In Toggle Aim mode, RB/RT are driven by aimLockKind so tapping off releases immediately
                            if (aimMode == 1 && (b == btns[2] || b == btns[3])) continue;
                            b.pressed = true;
                        }
                    }
                }
            }
            pushState();
            invalidate();
            return true;
        }

        private int scaledAlpha(int baseAlpha) {
            return Math.max(8, Math.min(255, Math.round(baseAlpha * opacity)));
        }

        private void drawStick(Canvas c, float cx, float cy, float r, float vx, float vy, String lbl, boolean selected) {
            fill.setColor(Color.argb(scaledAlpha(55), 20, 20, 20));
            stroke.setColor(editMode ? (selected ? 0xFFFFD54F : 0xCC4FC3F7) : Color.argb(scaledAlpha(140), 220, 220, 220));
            stroke.setStrokeWidth(selected ? 5f : 3f);
            c.drawCircle(cx, cy, r, fill);
            c.drawCircle(cx, cy, r, stroke);
            float kx = cx + vx * r * 0.68f, ky = cy + vy * r * 0.68f, kr = r * 0.42f;
            fill.setColor(Color.argb(scaledAlpha((vx != 0 || vy != 0) ? 150 : 95), 220, 220, 220));
            c.drawCircle(kx, ky, kr, fill);
            text.setColor(Color.argb(scaledAlpha(180), 20, 20, 20));
            text.setTextSize(kr * 0.65f);
            c.drawText(lbl, kx, ky - (text.descent() + text.ascent()) * 0.5f, text);
        }

        private void drawDpad(Canvas c, boolean selected) {
            float arm = dpR * 0.34f;
            fill.setColor(Color.argb(scaledAlpha(65), 20, 20, 20));
            stroke.setColor(editMode ? (selected ? 0xFFFFD54F : 0xCC4FC3F7) : Color.argb(scaledAlpha(140), 220, 220, 220));
            stroke.setStrokeWidth(selected ? 5f : 3f);
            rf.set(dpX - arm, dpY - dpR, dpX + arm, dpY + dpR);
            c.drawRoundRect(rf, 10, 10, fill); c.drawRoundRect(rf, 10, 10, stroke);
            rf.set(dpX - dpR, dpY - arm, dpX + dpR, dpY + arm);
            c.drawRoundRect(rf, 10, 10, fill); c.drawRoundRect(rf, 10, 10, stroke);
            fill.setColor(Color.argb(scaledAlpha(145), 255, 255, 255));
            if ((dpadMask & 0x0001) != 0) c.drawRect(dpX - arm, dpY - dpR, dpX + arm, dpY - arm, fill);
            if ((dpadMask & 0x0002) != 0) c.drawRect(dpX - arm, dpY + arm, dpX + arm, dpY + dpR, fill);
            if ((dpadMask & 0x0004) != 0) c.drawRect(dpX - dpR, dpY - arm, dpX - arm, dpY + arm, fill);
            if ((dpadMask & 0x0008) != 0) c.drawRect(dpX + arm, dpY - arm, dpX + dpR, dpY + arm, fill);
        }

        private int modernAccent(int i) {
            switch (i) {
            case 0:  return 0xFFFF9100; // LT -> REV (Exceed Flame Orange)
            case 1:  return 0xFFAB47BC; // LB -> DT (Devil Trigger Violet)
            case 2:  return 0xFFFF7043; // RB -> LOCK (Target Coral-Red)
            case 3:  return 0xFF26C6DA; // RT -> SWAP (Weapon Switch Cyan)
            case 4:  return 0xFFFFD54F; // BACK -> TAUNT (Gold)
            case 7:  return 0xFFB0BEC5; // START -> PAUSE
            case 9:  return 0xFF90CAF9; // R3 -> CAM Reset
            case 10: return 0xFF26A69A; // A -> JUMP (Emerald-Teal)
            case 11: return 0xFF29B6F6; // B -> STYLE / BUSTER (Devil Bringer Blue)
            case 12: return 0xFFFFB300; // X -> GUN (Gold)
            case 13: return 0xFFE53935; // Y -> ATK / SWORD (Crimson)
            case 14: return 0xFFFF5722; // FIRE combo
            default: return btns[i].accent;
            }
        }

        private String modernLabel(int i) {
            switch (i) {
            case 0:  return "REV";
            case 1:  return "DT";
            case 2:  return "LOCK";
            case 3:  return "SWAP";
            case 4:  return "TAUNT";
            case 7:  return "PAUSE";
            case 9:  return "CAM";
            case 10: return "JUMP";
            case 11: return "STYLE";
            case 12: return "GUN";
            case 13: return "ATK";
            case 14: return "COMBO";
            default: return btns[i].label;
            }
        }

        private void drawModernIcon(Canvas c, int i, float cx, float cy, float s, int col) {
            iconPaint.setColor(col);
            iconPaint.setStyle(Paint.Style.STROKE);
            iconPaint.setStrokeWidth(Math.max(2.6f, s * 0.14f));
            iconPath.reset();
            switch (i) {
            case 13: { // Y -> Sword / Melee Attack (diagonal greatsword with crossguard)
                iconPath.moveTo(cx - s * 0.58f, cy + s * 0.55f);
                iconPath.lineTo(cx + s * 0.58f, cy - s * 0.58f);
                iconPath.lineTo(cx + s * 0.25f, cy - s * 0.58f);
                iconPath.moveTo(cx + s * 0.58f, cy - s * 0.58f);
                iconPath.lineTo(cx + s * 0.58f, cy - s * 0.22f);
                // Crossguard
                iconPath.moveTo(cx - s * 0.48f, cy + s * 0.12f);
                iconPath.lineTo(cx - s * 0.08f, cy + s * 0.52f);
                c.drawPath(iconPath, iconPaint);
                // Secondary slash arc
                rf.set(cx - s * 0.68f, cy - s * 0.65f, cx + s * 0.65f, cy + s * 0.65f);
                iconPaint.setStrokeWidth(Math.max(2.0f, s * 0.09f));
                c.drawArc(rf, -55f, 95f, false, iconPaint);
                break;
            }
            case 10: { // A -> Jump (double upward wing chevron)
                iconPath.moveTo(cx - s * 0.55f, cy + s * 0.10f);
                iconPath.lineTo(cx, cy - s * 0.45f);
                iconPath.lineTo(cx + s * 0.55f, cy + s * 0.10f);
                iconPath.moveTo(cx - s * 0.40f, cy + s * 0.48f);
                iconPath.lineTo(cx, cy + s * 0.08f);
                iconPath.lineTo(cx + s * 0.40f, cy + s * 0.48f);
                c.drawPath(iconPath, iconPaint);
                break;
            }
            case 11: { // B -> Style / Devil Bringer (3-claw slash / energy burst)
                iconPath.moveTo(cx - s * 0.50f, cy + s * 0.45f);
                iconPath.quadTo(cx - s * 0.35f, cy - s * 0.15f, cx - s * 0.12f, cy - s * 0.55f);
                iconPath.moveTo(cx - s * 0.18f, cy + s * 0.52f);
                iconPath.quadTo(cx + s * 0.02f, cy - s * 0.08f, cx + s * 0.22f, cy - s * 0.55f);
                iconPath.moveTo(cx + s * 0.16f, cy + s * 0.48f);
                iconPath.quadTo(cx + s * 0.35f, cy - s * 0.02f, cx + s * 0.55f, cy - s * 0.38f);
                c.drawPath(iconPath, iconPaint);
                break;
            }
            case 12: { // X -> Gun / Shoot (pistol silhouette + muzzle spark)
                iconPath.moveTo(cx - s * 0.55f, cy - s * 0.10f);
                iconPath.lineTo(cx + s * 0.45f, cy - s * 0.10f);
                iconPath.lineTo(cx + s * 0.45f, cy + s * 0.14f);
                iconPath.lineTo(cx - s * 0.10f, cy + s * 0.14f);
                iconPath.lineTo(cx - s * 0.25f, cy + s * 0.52f);
                iconPath.lineTo(cx - s * 0.52f, cy + s * 0.52f);
                iconPath.lineTo(cx - s * 0.40f, cy + s * 0.10f);
                iconPath.close();
                c.drawPath(iconPath, iconPaint);
                // Muzzle flash rays
                c.drawLine(cx + s * 0.58f, cy - s * 0.02f, cx + s * 0.72f, cy - s * 0.02f, iconPaint);
                c.drawLine(cx + s * 0.54f, cy - s * 0.24f, cx + s * 0.66f, cy - s * 0.34f, iconPaint);
                c.drawLine(cx + s * 0.54f, cy + s * 0.20f, cx + s * 0.66f, cy + s * 0.30f, iconPaint);
                break;
            }
            case 2: { // RB -> Lock-On / Target Reticle
                c.drawCircle(cx, cy, s * 0.44f, iconPaint);
                c.drawLine(cx, cy - s * 0.68f, cx, cy - s * 0.28f, iconPaint);
                c.drawLine(cx, cy + s * 0.28f, cx, cy + s * 0.68f, iconPaint);
                c.drawLine(cx - s * 0.68f, cy, cx - s * 0.28f, cy, iconPaint);
                c.drawLine(cx + s * 0.28f, cy, cx + s * 0.68f, cy, iconPaint);
                iconPaint.setStyle(Paint.Style.FILL);
                c.drawCircle(cx, cy, Math.max(2.5f, s * 0.12f), iconPaint);
                break;
            }
            case 0: { // LT -> Exceed / Rev (lightning flame bolt)
                iconPath.moveTo(cx + s * 0.18f, cy - s * 0.62f);
                iconPath.lineTo(cx - s * 0.35f, cy + s * 0.05f);
                iconPath.lineTo(cx + s * 0.06f, cy + s * 0.05f);
                iconPath.lineTo(cx - s * 0.18f, cy + s * 0.62f);
                iconPath.lineTo(cx + s * 0.38f, cy - s * 0.08f);
                iconPath.lineTo(cx - s * 0.04f, cy - s * 0.08f);
                iconPath.close();
                c.drawPath(iconPath, iconPaint);
                break;
            }
            case 1: { // LB -> Devil Trigger (demon horns / wings V-emblem)
                iconPath.moveTo(cx - s * 0.58f, cy - s * 0.45f);
                iconPath.quadTo(cx - s * 0.48f, cy + s * 0.10f, cx, cy + s * 0.52f);
                iconPath.quadTo(cx + s * 0.48f, cy + s * 0.10f, cx + s * 0.58f, cy - s * 0.45f);
                iconPath.moveTo(cx - s * 0.30f, cy - s * 0.20f);
                iconPath.lineTo(cx, cy + s * 0.18f);
                iconPath.lineTo(cx + s * 0.30f, cy - s * 0.20f);
                c.drawPath(iconPath, iconPaint);
                break;
            }
            case 3: { // RT -> Weapon Swap (opposite arrows)
                iconPath.moveTo(cx - s * 0.48f, cy - s * 0.18f);
                iconPath.lineTo(cx + s * 0.48f, cy - s * 0.18f);
                iconPath.lineTo(cx + s * 0.22f, cy - s * 0.44f);
                iconPath.moveTo(cx + s * 0.48f, cy + s * 0.22f);
                iconPath.lineTo(cx - s * 0.48f, cy + s * 0.22f);
                iconPath.lineTo(cx - s * 0.22f, cy + s * 0.48f);
                c.drawPath(iconPath, iconPaint);
                break;
            }
            case 9: { // R3 -> Camera Reset (eye / lens)
                iconPath.moveTo(cx - s * 0.60f, cy);
                iconPath.quadTo(cx, cy - s * 0.52f, cx + s * 0.60f, cy);
                iconPath.quadTo(cx, cy + s * 0.52f, cx - s * 0.60f, cy);
                c.drawPath(iconPath, iconPaint);
                c.drawCircle(cx, cy, s * 0.20f, iconPaint);
                break;
            }
            case 14: { // FIRE / Combo (lock + spark)
                c.drawCircle(cx, cy, s * 0.42f, iconPaint);
                c.drawLine(cx - s * 0.55f, cy - s * 0.55f, cx + s * 0.55f, cy + s * 0.55f, iconPaint);
                c.drawLine(cx + s * 0.55f, cy - s * 0.55f, cx - s * 0.55f, cy + s * 0.55f, iconPaint);
                break;
            }
            default:
                break;
            }
        }

        @Override
        protected void onDraw(Canvas c) {
            for (int i = 0; i < btns.length; i++) {
                Btn b = btns[i];
                if (b.special == 5 && !showQuickFire) continue;
                if (hidden && b.special != 3 && b.special != 4) continue;
                boolean sel = editMode && dragTarget == i;
                boolean aimHeld = (!editMode && !hidden) && (
                    (aimMode == 1 && ((i == 2 && aimLockKind == 1) || (i == 3 && aimLockKind == 2))) ||
                    (aimMode == 2 && slideAimPid != -1 && ((i == 2 && slideAimKind == 1) || (i == 3 && slideAimKind == 2)))
                );
                boolean active = b.pressed || aimHeld;
                boolean modernCircle = isModernCircle(i);
                int accent = aimHeld ? 0xFFFF7043 : (controlStyle == 1 ? modernAccent(i) : b.accent);
                int baseFill = active ? 175 : ((b.special == 3 || b.special == 4) && hidden ? 40 : (modernCircle ? 115 : 75));
                int baseStrk = active ? 245 : ((b.special == 3 || b.special == 4) && hidden ? 90 : (modernCircle ? 205 : 165));
                int aFill = (hidden && (b.special == 3 || b.special == 4)) ? 45 : scaledAlpha(baseFill);
                int aStrk = (hidden && (b.special == 3 || b.special == 4)) ? 110 : scaledAlpha(baseStrk);

                if (modernCircle) {
                    // Sleek translucent obsidian glass core + glowing colored outer ring + vector icon + small label
                    int coreR = active ? Color.red(accent) : 16;
                    int coreG = active ? Color.green(accent) : 20;
                    int coreB = active ? Color.blue(accent) : 32;
                    fill.setColor(Color.argb(aFill, coreR, coreG, coreB));
                    stroke.setColor(editMode ? (sel ? 0xFFFFD54F : 0xCC4FC3F7)
                        : Color.argb(aStrk, Color.red(accent), Color.green(accent), Color.blue(accent)));
                    stroke.setStrokeWidth((sel || aimHeld || i == 13) ? 4.8f : 3.2f);
                    c.drawCircle(b.cx, b.cy, b.rx, fill);
                    c.drawCircle(b.cx, b.cy, b.rx, stroke);

                    // Subtle inner glow ring when pressed or on primary ATK
                    if (active || i == 13) {
                        stroke.setStrokeWidth(1.6f);
                        stroke.setColor(Color.argb(scaledAlpha(active ? 190 : 95), 255, 255, 255));
                        c.drawCircle(b.cx, b.cy, b.rx * 0.86f, stroke);
                    }

                    int icoCol = Color.argb(Math.min(255, aStrk + 35), 255, 255, 255);
                    drawModernIcon(c, i, b.cx, b.cy - b.rx * 0.14f, b.rx * 0.56f, icoCol);

                    String lbl = aimHeld ? "LOCKED" : modernLabel(i);
                    text.setColor(Color.argb(Math.min(255, aStrk + 30),
                        active ? 255 : Math.min(255, Color.red(accent) + 90),
                        active ? 255 : Math.min(255, Color.green(accent) + 90),
                        active ? 255 : Math.min(255, Color.blue(accent) + 90)));
                    text.setTextSize(b.rx * 0.30f);
                    c.drawText(lbl, b.cx, b.cy + b.rx * 0.64f, text);
                } else {
                    fill.setColor(Color.argb(aFill, Color.red(accent), Color.green(accent), Color.blue(accent)));
                    stroke.setColor(editMode ? (sel ? 0xFFFFD54F : 0xCC4FC3F7)
                        : Color.argb(aStrk, Color.red(accent), Color.green(accent), Color.blue(accent)));
                    stroke.setStrokeWidth((sel || aimHeld) ? 5f : 3f);
                    if (b.pill) {
                        rf.set(b.cx - b.rx, b.cy - b.ry, b.cx + b.rx, b.cy + b.ry);
                        c.drawRoundRect(rf, b.ry, b.ry, fill); c.drawRoundRect(rf, b.ry, b.ry, stroke);
                        text.setTextSize(b.ry * 0.86f);
                    } else {
                        c.drawCircle(b.cx, b.cy, b.rx, fill); c.drawCircle(b.cx, b.cy, b.rx, stroke);
                        text.setTextSize(b.special == 5 ? b.rx * 0.62f : b.rx * 0.95f);
                    }
                    text.setColor(Color.argb(Math.min(255, aStrk + 25), 255, 255, 255));
                    String lbl = (b.special == 3 && hidden) ? "PAD" : (aimHeld ? "LOCK" : (controlStyle == 1 ? modernLabel(i) : b.label));
                    c.drawText(lbl, b.cx, b.cy - (text.descent() + text.ascent()) * 0.5f, text);
                }
            }
            if (!hidden) {
                if (!dynamicLs || editMode) {
                    drawStick(c, lsX, lsY, lsR, lsValX, lsValY, controlStyle == 1 ? "MOVE" : "LS", editMode && dragTarget == -2);
                } else if (lsPid != -1) {
                    drawStick(c, dynLsX, dynLsY, lsR, lsValX, lsValY, controlStyle == 1 ? "MOVE" : "LS", false);
                }
                drawStick(c, rsX, rsY, rsR, rsValX, rsValY, controlStyle == 1 ? "CAM" : "RS", editMode && dragTarget == -3);
                drawDpad(c, editMode && dragTarget == -4);
            }
        }
    }
}

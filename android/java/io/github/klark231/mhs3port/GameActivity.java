package io.github.klark231.mhs3port;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.graphics.PixelFormat;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Toast;

import java.io.File;

// The game: the usual NativeActivity (libnier.so, android_main.cpp), with the touch controls on top.
// The NativeActivity keeps its window's surface and its input, so a view of its own wouldn't show: the controls go in a
// window of their own, a transparent panel over the game's (TYPE_APPLICATION_PANEL). It doesn't take the focus
// (FLAG_NOT_FOCUSABLE): the controller's keys and axes still go to the loader. Touches are its own; the ones that miss
// every control go on to the loader for the HUD panel (nativeTouchPoint).
public final class GameActivity extends NativeActivity implements TouchPad.Host {
    static {
        // (the NativeActivity loads libnier.so on its own; this registers it for the native methods here too)
        System.loadLibrary("nier");
    }

    static native void nativeTouch(long buttons, int sticksOn, float lx, float ly, float rx, float ry);
    static native void nativeTouchPoint(int action, float x, float y, long timeNs, int viewWidth, int viewHeight);
    static native void nativePad(float deadzone, float trigger, int rightAxes, long[] combos, long[] mapping);
    // The console keyboard's answer (1 typed, 2 cancelled, 3 couldn't show): registered by libnnsdk itself
    // (runtime/src/nnsdk/teclado_android.cpp), which asks for the box with askKeyboard
    static native void keyboardResult(int state, String text);

    private Controls controls;
    private TouchPad pad;
    private boolean shown;
    private CaptureButton capture;  // the floating capture button, while Debug → Capture button is on
    private WindowManager.LayoutParams captureLp;
    private Vibrator vibrator;
    private Rumble rumbler;  // the controller's motors (Rumble.java)
    private InputManager inputs;
    // In front: the loader keeps renewing the game's vibration while it's on (the game holds a value until it changes
    // it), so in the background it is ignored here, or the phone would buzz on behind another app.
    private volatile boolean resumed;

    // How often a moving stick redraws the touch controls (Settings → Display: touch_fps, 15 when not set)
    static final int[] TOUCH_FPS = {15, 30, 60};

    static int touchFps(Ini ini) {
        String v = ini.get("touch_fps");
        for (int fps : TOUCH_FPS)
            if (Integer.toString(fps).equals(v != null ? v.trim() : null)) return fps;
        return TOUCH_FPS[0];
    }

    private int touchFps() {
        File folder = SettingsMenu.gameFolder(this);
        return folder != null ? touchFps(new Ini(folder)) : TOUCH_FPS[0];
    }

    // Controllers plugged in or out: the touch controls hide while there is one (Settings → Controller)
    private final InputManager.InputDeviceListener padListener = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int id) { checkPad(); }
        @Override public void onInputDeviceRemoved(int id) { checkPad(); }
        @Override public void onInputDeviceChanged(int id) { checkPad(); }
    };

    // The name of a connected controller, or null. Only a real one counts: the phone's own buttons, fingerprint reader
    // and keyboards show up as joysticks or gamepads on some phones, so it has to be external, not virtual, have a
    // gamepad's face buttons or a stick, and not be named like one of those. (A handheld's built-in controller, like the
    // Retroid's, isn't external: its touch controls stay unless hidden by hand.)
    static String controllerConnected() {
        try {
            for (int id : InputDevice.getDeviceIds()) {
                InputDevice d = InputDevice.getDevice(id);
                if (d == null || d.isVirtual() || (Build.VERSION.SDK_INT >= 29 && !d.isExternal())) continue;
                int sources = d.getSources();
                boolean stick = (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
                if ((sources & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD && !stick) continue;
                String name = d.getName() == null ? "" : d.getName();
                String lower = name.toLowerCase(java.util.Locale.ROOT);
                boolean notPad = false;
                for (String word : new String[] {"virtual", "uinput", "gpio", "keypad", "consumer control", "qwerty", "fingerprint", "-fpc"})
                    notPad |= lower.contains(word);
                if (notPad) continue;
                boolean[] has = d.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B);
                if (has[0] || has[1] || stick) return name;  // (some controllers don't list their face buttons)
            }
        } catch (RuntimeException ignored) {
            // (a device gone while listed)
        }
        return null;
    }

    private void checkPad() {
        if (pad != null) pad.setPadConnected(controllerConnected() != null);
    }

    private android.net.wifi.WifiManager.MulticastLock lanLock;

    // This phone's addresses on its local networks (Wi-Fi, its hotspot, Ethernet), for the Multiplayer settings
    static java.util.List<String> localAddresses() {
        java.util.List<String> out = new java.util.ArrayList<>();
        try {
            for (java.net.NetworkInterface i : java.util.Collections.list(java.net.NetworkInterface.getNetworkInterfaces())) {
                if (!i.isUp() || i.isLoopback()) continue;
                for (java.net.InetAddress a : java.util.Collections.list(i.getInetAddresses()))
                    if (a instanceof java.net.Inet4Address && a.isSiteLocalAddress()) out.add(a.getHostAddress());
            }
        } catch (java.net.SocketException | RuntimeException ignored) {
            // (none to show)
        }
        return out;
    }

    @Override
    protected void onCreate(Bundle state) {
        noteLastExit();  // (before the game starts and opens its log)
        super.onCreate(state);
        // Expand into the cutout (Settings → Display): the game's window over the strip beside the camera too
        File folder = SettingsMenu.gameFolder(this);
        if (folder != null && new Ini(folder).on("cutout")) {
            WindowManager.LayoutParams attrs = getWindow().getAttributes();
            attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            getWindow().setAttributes(attrs);
        }
        controls = new Controls(this);
        vibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
        rumbler = new Rumble(this);
        applyPad();
        pad = new TouchPad(this, controls, this);
        pad.setPadConnected(controllerConnected() != null);
        inputs = (InputManager) getSystemService(Context.INPUT_SERVICE);
        if (inputs != null) inputs.registerInputDeviceListener(padListener, new Handler(Looper.getMainLooper()));
        // Local Play on the same Wi-Fi: phones find each other's rooms with a broadcast (ldn.cpp), which some phones' Wi-Fi
        // drops to save power unless an app holds this while it needs them
        try {
            android.net.wifi.WifiManager wifi = (android.net.wifi.WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
            if (wifi != null) {
                lanLock = wifi.createMulticastLock("mhs3port-local-play");
                lanLock.setReferenceCounted(false);
                lanLock.acquire();
            }
        } catch (RuntimeException e) {
            lanLock = null;  // (without it the search still asks the addresses typed in)
        }
        pad.setRedrawFps(touchFps());
        // The game's window has to be there to hang the panel on: after the first pass through the queue.
        getWindow().getDecorView().post(this::showPad);
        getWindow().getDecorView().post(turboWatch);
        applyRefreshRate();
        showSaveMessage();
    }

    // Frame generation with a target (Settings → Frame generation → Target) needs refreshes to show its pictures on:
    // Android gives a game's window 60 Hz unless it asks, and at 60 Hz 25 real fps can't become more than 50. So with
    // a target the window asks for the fastest mode at the screen's own size (90 or 120 Hz), and for the default again
    // without one.
    void applyRefreshRate() {
        File folder = SettingsMenu.gameFolder(this);
        boolean fast = Ini.fileOn(folder, "lsfg") && (Ini.fileOn(folder, "fg_target_60")
                || Ini.fileOn(folder, "fg_target_90") || Ini.fileOn(folder, "fg_target_120"));
        android.view.Display display = getWindowManager().getDefaultDisplay();
        if (display == null) return;
        android.view.Display.Mode now = display.getMode();
        int id = 0;
        if (fast) {
            float best = 0;
            for (android.view.Display.Mode mode : display.getSupportedModes())
                if (mode.getPhysicalWidth() == now.getPhysicalWidth() && mode.getPhysicalHeight() == now.getPhysicalHeight()
                        && mode.getRefreshRate() > best) {
                    best = mode.getRefreshRate();
                    id = mode.getModeId();
                }
        }
        WindowManager.LayoutParams attrs = getWindow().getAttributes();
        if (attrs.preferredDisplayModeId == id) return;
        attrs.preferredDisplayModeId = id;
        getWindow().setAttributes(attrs);
    }

    private static final String[] EXIT_REASONS = {"unknown", "the game closed itself", "killed by a signal",
        "killed by Android's low memory killer", "a Java crash", "a native crash", "not responding (ANR)",
        "failed to start", "a permission change", "too much CPU or memory use", "closed by the user (recent apps)",
        "force-stopped", "a process it depends on died", "other", "frozen", "a package change", "the app was updated"};

    // Why the last run ended, as Android recorded it, for the game to put in its log (<data>/last_exit.txt): a run killed
    // by the low memory killer or swiped away from recent apps gets no chance to write a line of its own.
    private void noteLastExit() {
        File folder = SettingsMenu.gameFolder(this);
        if (folder == null) return;
        try {
            ActivityManager am = (ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            java.util.List<ApplicationExitInfo> exits = am.getHistoricalProcessExitReasons(getPackageName(), 0, 1);
            if (exits.isEmpty()) return;
            ApplicationExitInfo e = exits.get(0);
            int reason = e.getReason();
            String line = String.format(java.util.Locale.ROOT, "last run ended %tF %<tT: %s%s (memory %d MB, %d MB resident)\n",
                    e.getTimestamp(), reason >= 0 && reason < EXIT_REASONS.length ? EXIT_REASONS[reason] : "reason " + reason,
                    e.getDescription() != null ? " (" + e.getDescription() + ")" : "", e.getPss() / 1024, e.getRss() / 1024);
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(new File(folder, "last_exit.txt"))) {
                out.write(line.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        } catch (java.io.IOException | RuntimeException ignored) {
        }
    }

    // Full screen for real: the Fullscreen theme only drops the status bar, so with three-button navigation (or a visible
    // gesture bar) the bottom bar sat over the game. Both bars hidden every time the window gets the focus (start-up and
    // coming back from another app); a swipe in from the edge shows them for a moment. Settings → Display → Show Android's
    // bars (the con_barras_sistema switch) keeps them.
    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) hideSystemBars();
    }

    private void hideSystemBars() {
        File folder = SettingsMenu.gameFolder(this);
        if (Ini.fileOn(folder, SettingsMenu.SYSTEM_BARS)) return;
        getWindow().setDecorFitsSystemWindows(false);
        WindowInsetsController bars = getWindow().getInsetsController();
        if (bars == null) return;
        bars.hide(WindowInsets.Type.systemBars());
        bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
    }

    private void showPad() {
        if (shown || isFinishing()) return;
        View decor = getWindow().getDecorView();
        if (decor.getWindowToken() == null) {  // (not yet: another round)
            decor.postDelayed(this::showPad, 50);
            return;
        }
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS | overlayAcceleration(),
                PixelFormat.TRANSLUCENT);
        lp.token = decor.getWindowToken();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        lp.setTitle("controles");
        try {
            getWindowManager().addView(pad, lp);
            shown = true;
            showCapture();
        } catch (RuntimeException e) {
            // (without the panel the game still has the controller and the HUD panel, as before)
            System.err.println("[controles] couldn't add the touch controls' window: " + e);
        }
    }

    // Settings → Display → Draw controls with the GPU (touch_gpu): the touch controls' window drawn by Android's
    // RenderThread through the GLES driver, or by the CPU. Mali's GLES driver has crashed on that thread while a game ran
    // on Vulkan, so it's off by default on MediaTek and Exynos chips. The controls only change when touched, so the CPU
    // has little to do. Read when the window is made.
    static boolean touchOnGpu(Ini ini) {
        String v = ini.get("touch_gpu");
        if (v != null) return ini.on("touch_gpu");
        return !maliSoc();
    }

    // A MediaTek or Exynos chip, from the SoC names Android gives
    static boolean maliSoc() {
        String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL : "";
        String all = (soc + " " + Build.HARDWARE + " " + Build.BOARD).toLowerCase(java.util.Locale.ROOT);
        return all.contains("mediatek") || all.matches(".*\\bmt\\d{4}.*") || all.contains("exynos") || all.matches(".*\\bs5e\\d.*");
    }

    private int overlayAcceleration() {
        File folder = SettingsMenu.gameFolder(this);
        boolean gpu = folder != null ? touchOnGpu(new Ini(folder)) : !maliSoc();
        return gpu ? WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED : 0;
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        applyTurbo(true);
    }

    static native void nativeTurbo(boolean on);
    static native void nativeTurboSet(boolean on);  // the touch controls' Turbo button
    static native long nativeTurboState();      // on (low 32 bits), the toggles' count (high): the hotkey toggles it too

    // GPU boost (Performance): on while the game is in front, if the switch is on and the phone has a Snapdragon (Adreno)
    private void applyTurbo(boolean front) {
        File folder = SettingsMenu.gameFolder(this);
        boolean on = front && folder != null && new Ini(folder).on("adreno_turbo") && adreno();
        try {
            nativeTurbo(on);
        } catch (UnsatisfiedLinkError ignored) {
            // (the game's library isn't loaded yet)
        }
    }

    static boolean adreno() {
        String soc = Build.VERSION.SDK_INT >= 31 ? (Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL) : Build.HARDWARE;
        soc = soc.toLowerCase(java.util.Locale.ROOT);
        return soc.contains("qualcomm") || soc.contains("qti") || soc.contains("qcom") || soc.startsWith("sm") || soc.contains(" sm");
    }

    // The settings menu, after the switch changes
    void refreshTurbo() {
        applyTurbo(resumed);
    }

    @Override
    protected void onPause() {
        resumed = false;
        applyTurbo(false);
        if (pad != null) pad.releaseAll();  // (a finger left on a button as the app goes doesn't keep it pressed)
        if (rumbler != null) rumbler.stop();  // (a controller left buzzing in the background)
        if (controls != null) controls.saveNow();  // (the app may not come back: swiped away from recents, killed for memory)
        super.onPause();
    }

    // The capture button goes in its own small window above the controls' one, only as big as the button, so touches
    // anywhere else go on to the controls and the game. It follows the switch: on and off from the menu, live.
    void showCapture() {
        if (!shown) return;
        File folder = SettingsMenu.gameFolder(this);
        boolean want = folder != null && Ini.fileOn(folder, CaptureButton.SWITCH);
        if (want == (capture != null)) return;
        if (!want) {
            try {
                getWindowManager().removeViewImmediate(capture);
            } catch (RuntimeException ignored) {
            }
            capture = null;
            return;
        }
        CaptureButton b = new CaptureButton(this, new CaptureButton.Host() {
            @Override public File folder() { return SettingsMenu.gameFolder(GameActivity.this); }
            @Override public void moved(int x, int y) { placeCapture(x, y); }
            @Override public void tick() { GameActivity.this.tick(); }
        });
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(b.size(), b.size(),
                WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                        | overlayAcceleration(),
                PixelFormat.TRANSLUCENT);
        lp.token = getWindow().getDecorView().getWindowToken();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        lp.gravity = Gravity.TOP | Gravity.LEFT;
        lp.setTitle("capture");
        try {
            getWindowManager().addView(b, lp);
            capture = b;
            captureLp = lp;
            placeCapture(b.x, b.y);
        } catch (RuntimeException e) {
            System.err.println("[controles] couldn't add the capture button: " + e);
        }
    }

    // Kept on the screen, even if it was left near an edge on a bigger screen or in the other orientation.
    private void placeCapture(int x, int y) {
        if (capture == null) return;
        View decor = getWindow().getDecorView();
        int size = capture.size();
        captureLp.x = capture.x = Math.max(0, Math.min(x, decor.getWidth() - size));
        captureLp.y = capture.y = Math.max(0, Math.min(y, decor.getHeight() - size));
        try {
            getWindowManager().updateViewLayout(capture, captureLp);
        } catch (RuntimeException ignored) {
        }
    }

    @Override
    protected void onDestroy() {
        if (inputs != null) inputs.unregisterInputDeviceListener(padListener);
        if (lanLock != null && lanLock.isHeld()) lanLock.release();
        if (shown) {
            try {
                getWindowManager().removeViewImmediate(pad);
            } catch (RuntimeException ignored) {
            }
            shown = false;
        }
        super.onDestroy();
    }

    // The controller's settings, to the loader
    void applyPad() {
        try {
            nativePad(controls.padDeadzone / 100f, controls.trigger / 100f, controls.rightAxes, controls.padCombos(),
                    controls.padMapping());
        } catch (UnsatisfiedLinkError e) {
            System.err.println("[controles] the loader has no nativePad: " + e);
        }
    }

    // Android's Back (the button, or the swipe from the left edge) opens the settings: the loader (android_main.cpp, from
    // a thread of its own) asks for the menu, as other emulators do
    public void backToSettings() {
        runOnUiThread(() -> {
            if (pad == null || isFinishing() || pad.editing) return;
            openMenu();
        });
    }

    void refresh() {
        controls.save();
        applyPad();
        pad.setRedrawFps(touchFps());
        pad.invalidate();
        applyRefreshRate();
    }

    void startEditing() {
        pad.releaseAll();
        pad.editing = true;
        pad.invalidate();
    }

    // Closes the game and opens it again (the launcher's activity, in a new task, started as this process ends)
    void restartGame() {
        Intent launch = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (launch != null && launch.getComponent() != null)
            startActivity(Intent.makeRestartActivityTask(launch.getComponent()));
        finishAffinity();
        android.os.Process.killProcess(android.os.Process.myPid());
    }

    // ---- TouchPad.Host ----

    @Override
    public void send(long buttons, int sticksOn, float lx, float ly, float rx, float ry) {
        try {
            nativeTouch(buttons, sticksOn, lx, ly, rx, ry);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    @Override
    public boolean modTouch(int action, int id, float screenX, float screenY) {
        return false;  // (no MOD UI in this port)
    }

    @Override
    public void toggleModUi() {
        // (no MOD UI in this port: the MOD control never shows)
    }

    // ---- Turbo (Settings → Performance → Turbo; runtime nnsdk/game_speed.cpp) -----------------------------------------

    @Override
    public void touchTurbo(boolean on) {
        try {
            nativeTurboSet(on);
            if (pad != null) pad.setTurbo(on, turboLabel());
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    // What the Turbo control shows while on: the speed (mhs3.ini turbo_speed, percent)
    String turboLabel() {
        File folder = SettingsMenu.gameFolder(this);
        int percent = turboPercent(folder != null ? new Ini(folder) : null);
        return percent % 100 == 0 ? "x" + (percent / 100) : "x" + String.format(java.util.Locale.ROOT, "%.2g", percent / 100.0);
    }

    static int turboPercent(Ini ini) {
        try {
            int v = Integer.parseInt(ini.get("turbo_speed").trim());
            return v >= 10 && v <= 1000 ? v : 200;
        } catch (RuntimeException e) {
            return 200;
        }
    }

    // The Turbo control follows the hotkey too
    private final Runnable turboWatch = new Runnable() {
        @Override public void run() {
            if (pad != null) {
                try {
                    pad.setTurbo((nativeTurboState() & 1) != 0, turboLabel());
                } catch (UnsatisfiedLinkError ignored) {
                }
            }
            if (!isFinishing()) getWindow().getDecorView().postDelayed(this, 300);
        }
    };

    @Override
    public void touchPoint(int action, float x, float y, long timeNs, int width, int height) {
        try {
            nativeTouchPoint(action, x, y, timeNs, width, height);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    // A short tap of the phone's motor on a press: light, medium or strong. With a motor without strength control, only
    // how long it lasts changes.
    @Override
    public void tick() {
        int level = controls.vibration;
        if (level <= 0 || vibrator == null || !vibrator.hasVibrator()) return;
        long ms = level == 1 ? 8 : level == 2 ? 14 : 22;
        int amplitude = level == 1 ? 60 : level == 2 ? 140 : 255;
        vibrator.vibrate(VibrationEffect.createOneShot(ms, vibrator.hasAmplitudeControl() ? amplitude
                                                                                          : VibrationEffect.DEFAULT_AMPLITUDE));
    }

    // Controller haptics, from the loader's own thread (android_main.cpp, rumble_pusher): the game's vibration as amplitudes
    // of its low and high bands, 0..1, at the strength Settings → Controller → Haptic feedback gives (0: off)
    void rumble(float low, float high) {
        Rumble r = rumbler;
        Controls c = controls;
        if (r != null && c != null && resumed) r.set(low, high, c.rumble, c.rumblePhone);
    }

    // Settings' Test button: a short pulse at the chosen strength. False: nothing with a motor to play it on.
    boolean rumbleTest() {
        Rumble r = rumbler;
        if (r == null || !r.available(controls.rumblePhone)) return false;
        r.test(controls.rumble, controls.rumblePhone);
        return true;
    }

    // ---- the console keyboard (nn::swkbd: the hunter's name and the like), in the settings menu's style ----------------

    private android.app.Dialog keyboard;
    private int keyboardSerial;  // the request the open box answers (askKeyboard)

    // From one of the game's threads (teclado_android.cpp): the box opens on this activity's thread. Touch buttons are let
    // go first, since the game waits on the text with whatever was held down.
    public void askKeyboard(String title, String message, String guide, String initial, String ok, int max, boolean password,
                            boolean multiline) {
        runOnUiThread(() -> {
            try {
                if (pad != null) pad.releaseAll();
                // Only the newest box answers: one still open from before is closed without a word, or its "cancelled"
                // would land on this request and the game would open the keyboard again, and again.
                final int serial = ++keyboardSerial;
                if (keyboard != null) keyboard.dismiss();
                keyboard = new TextPrompt(this, SettingsMenu.usesChinese(this)).show(title, guide, initial, message, 0, max,
                        password, multiline, text -> {
                            if (serial != keyboardSerial) return;
                            keyboard = null;
                            if (pad != null) pad.releaseAll();
                            keyboardResult(text != null ? 1 : 2, text);
                        });
            } catch (RuntimeException e) {
                System.err.println("[keyboard] couldn't show the text box: " + e);
                keyboardResult(3, null);
            }
        });
    }

    // The game took its keyboard away: closed, as cancelled
    public void closeKeyboard() {
        runOnUiThread(() -> {
            if (keyboard != null) keyboard.dismiss();
        });
    }

    @Override
    public void openMenu() {
        pad.releaseAll();
        new SettingsMenu(this, controls).show();
    }

    @Override
    public void editDone() {
        controls.saveNow();
        pad.invalidate();
    }

    @Override
    public void layoutChanged() {
        controls.save();
    }

    @Override
    public void buttonRemoved() {
        controls.save();
        applyPad();  // (its controller buttons go with it)
    }

    @Override
    public void editControl(Controls.Ctl c) {
        new SettingsMenu(this, controls).editControl(c);
    }

    @Override
    public void addButton(int k) {
        new SettingsMenu(this, controls).editCombo(k);
    }

    // ---- pictures for buttons, layout files and the frame generation DLL (the system's file picker answers in
    // onActivityResult) ------------------------------------------------------------------------------------------------

    private static final int PICK_IMAGE = 41, EXPORT_LAYOUT = 42, IMPORT_LAYOUT = 43, IMPORT_DLL = 47, IMPORT_SHADERS = 48,
            EXPORT_SHADERS = 49, SAVE_ZIP = 50, SAVE_FOLDER = 51, SAVE_OUT = 52, IMPORT_MOD = 53, IMPORT_CHEATS = 54,
            IMPORT_RESHADE_PACK = 55, IMPORT_RESHADE_PRESET = 56;
    private Controls.Ctl imageFor;      // the control a picked image goes to
    private Runnable afterPick;         // the menu or the editor's dialog, shown again

    void pickImage(Controls.Ctl c, Runnable after) {
        imageFor = c;
        afterPick = after;
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("image/*"), PICK_IMAGE);
    }

    void exportLayout() {
        start(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip")
                .putExtra(Intent.EXTRA_TITLE, "mhs3-touch-layout.zip"), EXPORT_LAYOUT);
    }

    void importLayout() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/x-zip-compressed",
                        "application/octet-stream"}), IMPORT_LAYOUT);
    }

    // Settings → Frame generation: the player's own Lossless.dll (Lossless Scaling), copied to the app's internal storage,
    // where the runtime looks for it first (nvn/lsfg/dll.cpp)
    void importLosslessDll() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), IMPORT_DLL);
    }

    // Settings → Performance → Shader pack (ShaderPack): a .pack or a zip in, the pack and its caches out as a zip
    void importShaders() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), IMPORT_SHADERS);
    }

    void exportShaders() {
        start(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip")
                .putExtra(Intent.EXTRA_TITLE, "mhs3-shaders.zip"), EXPORT_SHADERS);
    }

    private void shadersPicked(int request, Uri uri) {
        File data = SettingsMenu.gameFolder(this);
        if (uri == null || data == null) {
            new SettingsMenu(this, controls).show();
            return;
        }
        Toast.makeText(this, request == IMPORT_SHADERS ? "Importing shaders…" : "Exporting shaders…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String done;
            try {
                done = request == IMPORT_SHADERS ? "Shader pack: " + ShaderPack.install(getContentResolver(), uri, data)
                                                 : "Shaders: " + ShaderPack.export(getContentResolver(), uri, data);
            } catch (java.io.IOException | RuntimeException e) {
                done = (request == IMPORT_SHADERS ? "Couldn't import it: " : "Couldn't export them: ") + e.getMessage();
            }
            final String msg = done;
            runOnUiThread(() -> {
                Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                if (!isFinishing()) new SettingsMenu(this, controls).show();
            });
        }, "ShaderPack").start();
    }

    // The app's own copy, in its internal storage (NIER_INTERNO: the runtime looks there first, nvn/lsfg/dll.cpp). The data
    // folder sits in shared storage, where the app can't always make folders ("can't make .../Download/...").
    // ---- Settings → Saves (SaveFiles): pick a zip or a folder, or where an exported zip goes ----------------------------

    private SaveFiles.Zip outgoing;  // a zip made, waiting for the picker to say where it goes

    void pickSave(boolean folder) {
        if (folder) start(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), SAVE_FOLDER);
        else start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/x-zip-compressed",
                        "application/octet-stream"}), SAVE_ZIP);
    }

    void exportSave() {
        File data = SettingsMenu.gameFolder(this);
        if (data == null) return;
        Toast.makeText(this, "Packing…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                SaveFiles.Zip z = SaveFiles.exportSwitch(data);
                runOnUiThread(() -> saveZip(z));
            } catch (java.io.IOException | RuntimeException e) {
                saveDone("Couldn't export it: " + e.getMessage());
            }
        }, "SaveExport").start();
    }

    private void saveZip(SaveFiles.Zip z) {
        outgoing = z;
        start(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip")
                .putExtra(Intent.EXTRA_TITLE, z.name), SAVE_OUT);
    }

    private void savePicked(int request, Uri uri) {
        File data = SettingsMenu.gameFolder(this);
        if (uri == null || data == null) {
            new SettingsMenu(this, controls).show();
            return;
        }
        Toast.makeText(this, "Reading the save…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                SaveFiles.Incoming in = request == SAVE_FOLDER ? SaveFiles.readFolder(getContentResolver(), uri)
                                                               : SaveFiles.readZip(getContentResolver(), uri);
                String done = SaveFiles.install(data, in);
                runOnUiThread(() -> saveOver(done));
            } catch (java.io.IOException | RuntimeException e) {
                saveDone("Couldn't import it: " + e.getMessage());
            }
        }, "SaveImport").start();
    }

    private void saveWritten(Uri uri) {
        SaveFiles.Zip z = outgoing;
        outgoing = null;
        if (uri == null || z == null) {
            saveDone(null);
            return;
        }
        new Thread(() -> {
            try {
                SaveFiles.write(getContentResolver(), uri, z.bytes);
                saveDone(z.message);
            } catch (java.io.IOException | RuntimeException e) {
                saveDone("Couldn't write it: " + e.getMessage());
            }
        }, "SaveWrite").start();
    }

    // The menu again, on Saves, with what happened
    private void saveDone(String message) {
        runOnUiThread(() -> {
            if (message != null) SettingsMenu.saveMessage = message;
            if (!isFinishing()) new SettingsMenu(this, controls).show();
        });
    }

    // A save was put in place of the one the game has loaded. The game would write its own back the next time it saves
    // (an autosave is enough), so it closes now, without saving; the message is shown on the next start.
    void saveOver(String message) {
        File data = SettingsMenu.gameFolder(this);
        try {
            if (data != null) java.nio.file.Files.write(SaveFiles.pendingMessage(data).toPath(),
                    message.getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (java.io.IOException ignored) {
            // (only the message is lost)
        }
        Toast.makeText(this, "Save in place. The game closes now; open it again to play it.", Toast.LENGTH_LONG).show();
        getWindow().getDecorView().postDelayed(() -> {
            finishAffinity();
            android.os.Process.killProcess(android.os.Process.myPid());
        }, 2500);
    }

    // What the last import or restore said, once
    private void showSaveMessage() {
        File data = SettingsMenu.gameFolder(this);
        if (data == null) return;
        File f = SaveFiles.pendingMessage(data);
        if (!f.isFile()) return;
        try {
            String m = new String(java.nio.file.Files.readAllBytes(f.toPath()), java.nio.charset.StandardCharsets.UTF_8);
            f.delete();
            Toast.makeText(this, m, Toast.LENGTH_LONG).show();
        } catch (java.io.IOException ignored) {
            // (nothing imported)
        }
    }

    // ---- Settings → Mods & cheats (ModFiles) ----------------------------------------------------------------------------

    boolean restartPending;  // a mod with game files was added, removed or switched: those load when the game starts

    void importMod() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/x-zip-compressed",
                        "application/vnd.rar", "application/x-rar-compressed", "application/x-rar",
                        "application/x-7z-compressed", "application/octet-stream"}), IMPORT_MOD);
    }

    void importCheats() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"text/plain", "application/octet-stream"}), IMPORT_CHEATS);
    }

    private void modPicked(int request, Uri uri) {
        File data = SettingsMenu.gameFolder(this);
        if (uri == null || data == null) {
            new SettingsMenu(this, controls).show();
            return;
        }
        Toast.makeText(this, request == IMPORT_MOD ? "Adding the mod…" : "Adding the cheats…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String done;
            boolean game = false;
            try {
                if (request == IMPORT_MOD) {
                    done = "Mod added: " + ModFiles.importZip(getContentResolver(), uri, data);
                    File made = ModFiles.lastImported;
                    game = made != null && new File(made, "romfs").isDirectory();
                } else {
                    done = "Cheats added to the mod " + ModFiles.importCheats(getContentResolver(), uri, data)
                            + ". Turn them on below; they work within a second.";
                }
            } catch (java.io.IOException | RuntimeException e) {
                done = "Couldn't add it: " + e.getMessage();
            }
            final String msg = done;
            final boolean restart = game;
            runOnUiThread(() -> {
                if (restart) restartPending = true;
                SettingsMenu.modMessage = msg + (restart ? " Its game files load the next time the game starts." : "");
                if (!isFinishing()) new SettingsMenu(this, controls).show();
            });
        }, "ModImport").start();
    }

    // ---- Settings → Graphics → ReShade (ReShadeFiles) -------------------------------------------------------------------

    void importReShadePack() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/x-zip-compressed",
                        "application/octet-stream"}), IMPORT_RESHADE_PACK);
    }

    void importReShadePreset() {
        start(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"text/plain", "application/octet-stream"}), IMPORT_RESHADE_PRESET);
    }

    private void reshadePicked(int request, Uri uri) {
        File data = SettingsMenu.gameFolder(this);
        if (uri == null || data == null) {
            new SettingsMenu(this, controls).show();
            return;
        }
        Toast.makeText(this, request == IMPORT_RESHADE_PACK ? "Adding the shader pack…" : "Adding the preset…",
                Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String done;
            String select = null;
            try {
                if (request == IMPORT_RESHADE_PACK) {
                    done = "Shader pack added: " + ReShadeFiles.importPack(getContentResolver(), uri, data);
                    select = ReShadeFiles.lastPreset;
                } else {
                    select = ReShadeFiles.importPreset(getContentResolver(), uri, data);
                    done = "Preset added: " + select;
                }
                if (select != null) done += ". It's the preset in use now.";
            } catch (java.io.IOException | RuntimeException e) {
                done = "Couldn't add it: " + e.getMessage();
            }
            final String msg = done;
            final String preset = select;
            runOnUiThread(() -> {
                if (preset != null) {
                    Ini ini = new Ini(data);
                    ini.set("reshade_preset", preset);
                    ini.set("reshade", "1");
                }
                SettingsMenu.reshadeMessage = msg;
                if (!isFinishing()) new SettingsMenu(this, controls).show();
            });
        }, "ReShadeImport").start();
    }

    static File losslessDll(android.content.Context context) {
        return new File(context.getFilesDir(), "Lossless.dll");
    }

    // Any copy the runtime would find: the app's own, <data>/lsfg/Lossless.dll, or one in Download
    static boolean hasLosslessDll(android.content.Context context, File data) {
        return losslessDll(context).isFile() || (data != null && new File(new File(data, "lsfg"), "Lossless.dll").isFile())
                || new File("/storage/emulated/0/Download/Lossless.dll").isFile()
                || new File("/storage/emulated/0/Download/lsfg-vk.dll").isFile();
    }

    private void dllPicked(Uri uri) {
        File target = losslessDll(this);
        if (uri == null) {
            new SettingsMenu(this, controls).show();
            return;
        }
        Toast.makeText(this, "Copying Lossless.dll…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String done;
            File tmp = new File(target.getParentFile(), "Lossless.dll.tmp");
            try {
                if (!target.getParentFile().isDirectory() && !target.getParentFile().mkdirs())
                    throw new java.io.IOException("can't make " + target.getParentFile());
                long size;
                try (java.io.InputStream in = getContentResolver().openInputStream(uri)) {
                    if (in == null) throw new java.io.IOException("can't open it");
                    size = java.nio.file.Files.copy(in, tmp.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
                byte[] head = new byte[2];
                try (java.io.FileInputStream in = new java.io.FileInputStream(tmp)) {
                    if (in.read(head) != 2 || head[0] != 'M' || head[1] != 'Z') throw new java.io.IOException("that isn't a DLL");
                }
                java.nio.file.Files.move(tmp.toPath(), target.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                done = String.format(java.util.Locale.ROOT, "Lossless.dll imported (%.1f MB). It's used from the next start.",
                        size / 1048576.0);
            } catch (java.io.IOException | RuntimeException e) {
                tmp.delete();
                done = "Couldn't import it: " + e.getMessage();
            }
            final String msg = done;
            runOnUiThread(() -> {
                Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                if (!isFinishing()) new SettingsMenu(this, controls).show();
            });
        }, "DllImport").start();
    }

    private void start(Intent i, int request) {
        if (pad != null) pad.releaseAll();
        try {
            startActivityForResult(i, request);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, "No file picker on this phone", Toast.LENGTH_LONG).show();
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        Uri uri = result == RESULT_OK && data != null ? data.getData() : null;
        if (request == IMPORT_DLL) {
            dllPicked(uri);
        } else if (request == IMPORT_MOD || request == IMPORT_CHEATS) {
            modPicked(request, uri);
        } else if (request == IMPORT_RESHADE_PACK || request == IMPORT_RESHADE_PRESET) {
            reshadePicked(request, uri);
        } else if (request == SAVE_ZIP || request == SAVE_FOLDER) {
            savePicked(request, uri);
        } else if (request == SAVE_OUT) {
            saveWritten(uri);
        } else if (request == IMPORT_SHADERS || request == EXPORT_SHADERS) {
            shadersPicked(request, uri);
        } else if (request == PICK_IMAGE) {
            if (uri != null && imageFor != null) {
                try {
                    controls.setImage(imageFor, LayoutFiles.readImage(getContentResolver(), uri));
                } catch (java.io.IOException | RuntimeException e) {
                    Toast.makeText(this, "Couldn't use that image: " + e.getMessage(), Toast.LENGTH_LONG).show();
                }
                refresh();
            }
            Runnable after = afterPick;
            imageFor = null;
            afterPick = null;
            if (after != null) after.run();
        } else if ((request == EXPORT_LAYOUT || request == IMPORT_LAYOUT) && uri != null) {
            try {
                if (request == EXPORT_LAYOUT) {
                    LayoutFiles.export(controls, getContentResolver(), uri);
                    Toast.makeText(this, "Layout exported", Toast.LENGTH_SHORT).show();
                } else {
                    LayoutFiles.importFrom(controls, getContentResolver(), uri);
                    controls.saveNow();
                    refresh();
                    Toast.makeText(this, "Layout imported", Toast.LENGTH_SHORT).show();
                }
            } catch (java.io.IOException | RuntimeException e) {
                Toast.makeText(this, (request == EXPORT_LAYOUT ? "Export failed: " : "Import failed: ") + e.getMessage(),
                        Toast.LENGTH_LONG).show();
            }
        }
    }
}

package io.github.klark231.mhs3port;

import android.app.Dialog;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.util.DisplayMetrics;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.IntConsumer;
import java.util.function.IntSupplier;

// Settings menu drawn over the game, in the same style as the MH Rise port's: dark wine panels with a bronze border, gold
// titles over the red and green rule, and a "?" on each row that expands its help text. Opened from the gear button
// of the touch controls, or Android's Back. Sections on the left, the selected section's rows on the right.
// Control settings are saved and applied right away (GameActivity.refresh). Display, Graphics, Frame generation and
// Debug are the game's switches: empty files in the data folder (runtime/src/nnsdk/nvn/flags.h) that the game checks
// once a second. The ones only read at start-up say so in their help. The app's own choices go in mhs3.ini (Ini).
final class SettingsMenu {
    // The picture filters, in the order of runtime/src/nnsdk/nvn/shaders/filters.comp (mhs3.ini picture_filter = index)
    private static final int FILTER_COUNT = 10;
    // mhs3.ini filter = 1..12 from before (the Winlator presets and Cartoon): the nearest of today's, as filters.cpp
    // reads it
    private static final int[] OLD_FILTERS = {0, 3, 5, 4, 6, 2, 5, 4, 0, 2, 0, 2, 9};
    static final int PANEL = 0xF0201010, ROW = 0xFF2C1614, EDGE = 0xFFC49646, GOLD = 0xFFE2B65C, CREAM = 0xFFF0E4C8,
            DIM = 0xFFB09C84, RED = 0xFFB0221E, GREEN = 0xFF508E36;

    // Switches the loader and the Java side read as files (android_main.cpp, GameActivity)
    static final String SYSTEM_BARS = "con_barras_sistema", TV_MODE = "modo_tv", CHOOSE_FOLDER = "elegir_carpeta";

    private static int section = 0;  // last one opened (for the life of the process)

    private final GameActivity activity;
    private final Controls cfg;
    private final Dialog dialog;
    private final LinearLayout list, sections;
    private final ScrollView scroll;
    private final TextView sub;
    private final File folder;  // the data folder (files/carpeta.txt): saves, log, mhs3.ini and the switches
    private final Ini ini;
    private final float scale;  // menu size (Display > Menu size): text and spacing, 0.8 by default
    static final String PREFS = "menu", SCALE_KEY = "escala";
    static final int SCALE_DEFAULT = 80;
    private static final String LANGUAGE_KEY = "language";
    static final String[] LANGUAGES = {"English", "简体中文"};

    static boolean usesChinese(android.content.Context context) {
        return "zh-Hans".equals(context.getSharedPreferences(PREFS, 0).getString(LANGUAGE_KEY, "en"));
    }

    static void setChinese(android.content.Context context, boolean chinese) {
        context.getSharedPreferences(PREFS, 0).edit().putString(LANGUAGE_KEY, chinese ? "zh-Hans" : "en").apply();
    }

    private final boolean chinese;
    private final String[] mapNames;

    private String tr(String english, String simplifiedChinese) {
        return chinese ? simplifiedChinese : english;
    }

    SettingsMenu(GameActivity activity, Controls cfg) {
        this.activity = activity;
        this.cfg = cfg;
        chinese = usesChinese(activity);
        mapNames = mappingNames();
        this.scale = sizeFactor(activity);
        dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);

        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackground(plate(PANEL, 2, 0));

        // top bar: "SETTINGS ◆ <section>" and the X, with the red and green rule under it
        LinearLayout top = new LinearLayout(activity);
        top.setGravity(Gravity.CENTER_VERTICAL);
        top.setPadding(dp(18), dp(10), dp(10), dp(10));
        TextView title = text(tr("SETTINGS", "设置"), 22, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        sub = text("", 17, CREAM, false);
        TextView close = text("✕", 22, CREAM, false);
        close.setPadding(dp(14), dp(4), dp(14), dp(4));
        close.setBackground(plate(0xFF1A0C09, 1, 2));
        close.setOnClickListener(v -> dialog.dismiss());
        top.addView(title);
        top.addView(sub, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        top.addView(close);
        root.addView(top);
        root.addView(rule(RED, 2));
        root.addView(rule(GREEN, 1));

        folder = gameFolder(activity);
        ini = new Ini(folder);
        LinearLayout body = new LinearLayout(activity);
        sections = new LinearLayout(activity);
        sections.setOrientation(LinearLayout.VERTICAL);
        sections.setPadding(dp(10), dp(8), dp(6), dp(10));
        ScrollView side = new ScrollView(activity);
        side.addView(sections);
        body.addView(side, new LinearLayout.LayoutParams(dp(176), ViewGroup.LayoutParams.MATCH_PARENT));
        View divider = new View(activity);
        divider.setBackgroundColor(EDGE);
        body.addView(divider, new LinearLayout.LayoutParams(dp(1), ViewGroup.LayoutParams.MATCH_PARENT));
        list = new LinearLayout(activity);
        list.setOrientation(LinearLayout.VERTICAL);
        list.setPadding(dp(12), dp(6), dp(12), dp(12));
        scroll = new ScrollView(activity);
        scroll.addView(list);
        body.addView(scroll, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1));
        root.addView(body, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        build();

        dialog.setContentView(root);
        Window w = dialog.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            DisplayMetrics m = activity.getResources().getDisplayMetrics();
            w.setLayout(Math.min(dp(940), (int) (m.widthPixels * 0.94f)), (int) (m.heightPixels * 0.92f));
        }
    }

    void show() { dialog.show(); }

    private void changed() { activity.refresh(); }

    // ---- sections -------------------------------------------------------------------------------------------------------

    private String[] sectionNames() {
        return new String[] {tr("Display", "显示"), tr("Graphics", "图形"), tr("GPU driver", "GPU 驱动"), tr("Frame generation", "帧生成"),
                tr("Performance", "性能"), tr("Touch controls", "触控"), tr("Controller", "实体手柄"), tr("Multiplayer", "多人游戏"),
                tr("Saves", "存档"),
                tr("Mods & cheats", "MOD 与金手指"), tr("Debug", "调试")};
    }

    private void build() {
        String[] names = sectionNames();
        if (section >= names.length) section = 0;
        sections.removeAllViews();
        for (int i = 0; i < names.length; i++) {
            final int k = i;
            boolean on = k == section;
            TextView b = text(names[k], 15, on ? GOLD : CREAM, on);
            b.setPadding(dp(12), dp(11), dp(8), dp(11));
            b.setBackground(plate(on ? 0xFF3E2616 : ROW, on ? 2 : 1, 2));
            b.setOnClickListener(v -> {
                section = k;
                build();
                scroll.scrollTo(0, 0);
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(4);
            sections.addView(b, lp);
        }
        sub.setText("  ◆  " + names[section]);
        list.removeAllViews();
        switch (section) {
            case 0: buildDisplay(); break;
            case 1: buildGraphics(); break;
            case 2: buildDriver(); break;
            case 3: buildFrameGen(); break;
            case 4: buildPerformance(); break;
            case 5: buildTouch(); break;
            case 6: buildController(); break;
            case 7: buildMultiplayer(); break;
            case 8: buildSaves(); break;
            case 9: buildMods(); break;
            default: buildDebug(); break;
        }
    }

    // Local Play over the internet (runtime/src/nnsdk/ldn.cpp): hubs created in the game's Local Play are listed on the
    // hub servers, and the game's hub search shows theirs. Saved as plain text files in the game folder: hub_servers (one
    // per line, "#" in front for one switched off, "off" for none), hub_key, hub_hosts and hub_port. Read when a hub is
    // created or searched for, so changes apply without a restart. Not the MHGU hub servers: their owners asked for
    // other games' hubs to stay off them.
    private static final String[] DEFAULT_SERVERS = {"meoli.viewdns.net"};
    private static final String RETIRED_SERVER = "morerokk-mhgurecomp-ldnserver.duckdns.org";

    private List<String> lines(String name) {
        List<String> out = new ArrayList<>();
        if (folder == null) return out;
        try {
            for (String l : Files.readAllLines(new File(folder, name).toPath())) {
                l = l.trim();
                if (!l.isEmpty()) out.add(l);
            }
        } catch (IOException ignored) {
            // (not there yet)
        }
        return out;
    }

    private void writeLines(String name, List<String> list) {
        if (folder == null) return;
        try {
            Files.write(new File(folder, name).toPath(), (String.join("\n", list) + "\n").getBytes());
        } catch (IOException ignored) {
            // (storage refused: the row shows the old value)
        }
    }

    private List<String> servers() {
        List<String> l = lines("hub_servers");
        if (l.isEmpty()) return new ArrayList<>(Arrays.asList(DEFAULT_SERVERS));
        if (l.size() == 1 && l.get(0).equals("off")) return new ArrayList<>();
        l.removeIf(x -> x.replace("#", "").trim().startsWith(RETIRED_SERVER));  // (an older list saved with it)
        return l;
    }

    private void ask(String title, String guide, String initial, int max, java.util.function.Consumer<String> done) {
        new TextPrompt(activity, chinese).show(title, guide, initial, "", 0, max, false, false, text -> {
            if (text != null) done.accept(text.trim());
            build();
        });
    }

    private void buildMultiplayer() {
        note(tr("Local Play (local wireless co-op and versus) over the internet: a room you create in the game's local play is "
                + "listed on the hub servers below, and searching shows the ones there. Only Persona 3 Reload players are "
                + "listed (not MH Rise's or MHGU's). No port forwarding needed.", "通过互联网使用「本地通信」（本地合作与对战）：在游戏中创建的房间会发布到下列服务器，搜索时显示服务器上的房间。只显示《物语2》的玩家（不含《崛起》与 MHGU），无需端口转发。"));
        header(tr("Matchmaking", "匹配"));
        List<String> key = lines("hub_key");
        row(tr("Matchmaking key", "匹配密钥"), key.isEmpty() ? tr("None", "无") : "••••",
                tr("Players who enter the same key only see each other's rooms. Empty: public, seen by everyone without a key. "
                        + "Only a hash of it is sent.", "使用相同密钥的玩家只能看到彼此的房间。留空参与公开匹配。仅发送密钥的哈希值。"),
                v -> ask(tr("Matchmaking key", "匹配密钥"), tr("Empty for public rooms", "公开匹配请留空"), key.isEmpty() ? "" : key.get(0), 64, text -> {
                    if (text.isEmpty()) new File(folder, "hub_key").delete();
                    else writeLines("hub_key", Arrays.asList(text));
                }), false);

        header(tr("Hub servers", "联机服务器"));
        List<String> list = servers();
        if (list.isEmpty()) note(tr("No hub servers: only the search hosts below.", "没有服务器，仅使用下方的直连主机。"));
        else note(tr("Tap a server to switch it on or off, or to remove it. Rooms are listed on, and searched for in, every "
                + "server that's on.", "点按服务器可启用、停用或移除。房间会在所有已启用的服务器上发布和搜索。"));
        for (int i = 0; i < list.size(); i++) {
            final int k = i;
            final boolean on = !list.get(i).startsWith("#");
            final String name = on ? list.get(i) : list.get(i).substring(1).trim();
            row(name, (on ? tr("On", "开") : tr("Off", "关")) + "  ▾", tr("On: rooms are listed and searched for here. Off: kept in the list, "
                    + "not used.", "开启后在此发布和搜索房间；关闭后保留地址。"), v -> dropDown(name, new String[] {tr("On", "开"), tr("Off", "关"), tr("Remove", "移除")}, on ? 0 : 1, pick -> {
                        List<String> l = servers();
                        if (k >= l.size()) return;
                        if (pick == 2) l.remove(k);
                        else l.set(k, pick == 0 ? name : "#" + name);
                        writeLines("hub_servers", l.isEmpty() ? Arrays.asList("off") : l);
                        build();
                    }), false);
        }
        action(tr("Add hub server", "添加联机服务器"), tr("A hub server's address: name or IP, and :port if it isn't 39510.", "输入服务器域名或 IP。端口不是 39510 时请附加端口号。"),
                () -> ask(tr("Add hub server", "添加联机服务器"), tr("host or host:port", "主机或主机:端口"), "", 128, text -> {
                    if (text.isEmpty() || text.startsWith("#")) return;
                    List<String> l = servers();
                    if (!l.contains(text) && !l.contains("#" + text)) l.add(text);
                    writeLines("hub_servers", l);
                }));
        action(tr("Restore the default server", "恢复默认服务器"), tr("Back to the list it comes with: ", "恢复预置服务器列表：") + String.join(", ", DEFAULT_SERVERS) + ".",
                () -> {
                    new File(folder, "hub_servers").delete();
                    build();
                });

        header(tr("Direct connections", "直接连接"));
        List<String> here = GameActivity.localAddresses();
        note(tr("On the same Wi-Fi or hotspot, phones find each other's rooms by themselves (with the same matchmaking key). "
                        + "If one doesn't show up, add the other phone's address below.", "在同一 Wi-Fi 或热点下，手机会自动找到彼此的房间（需相同匹配密钥）。若找不到，请在下方添加另一台手机的地址。")
                + (here.isEmpty() ? "" : tr(" This phone: ", " 本机地址：") + String.join(", ", here)));
        List<String> hosts = lines("hub_hosts");
        for (int i = 0; i < hosts.size(); i++) {
            final int k = i;
            row(hosts.get(i), tr("Remove", "移除"), tr("Tap to remove this host.", "点按移除此主机。"), v -> {
                List<String> l = lines("hub_hosts");
                if (k < l.size()) l.remove(k);
                writeLines("hub_hosts", l);
                build();
            }, false);
        }
        action(tr("Add search host", "添加搜索主机"), tr("Another phone's address (IP, or IP:port) to look for its room directly: one the "
                + "search doesn't find by itself, or one elsewhere with its port forwarded.", "输入另一台设备的 IP 或 IP:端口以直接搜索其房间：用于自动搜索找不到的设备，或已配置端口转发的远程设备。"), () -> ask(tr("Add search host", "添加搜索主机"), tr("IP or IP:port", "IP 或 IP:端口"), "", 128, text -> {
                    if (text.isEmpty()) return;
                    List<String> l = lines("hub_hosts");
                    if (!l.contains(text)) l.add(text);
                    writeLines("hub_hosts", l);
                }));
        List<String> port = lines("hub_port");
        String portNow = port.isEmpty() ? "39510" : port.get(0);
        row(tr("Port", "端口"), portNow.equals("0") ? tr("Off", "关") : portNow,
                tr("The TCP port a room you create listens on for direct connections (0: off). Hub servers don't need it.", "直连时本机房间监听的 TCP 端口，0 表示关闭。使用联机服务器时无需设置。"),
                v -> ask(tr("Port", "端口"), tr("1-65535, or 0 for off", "1 至 65535，0 表示关闭"), portNow, 5, text -> {
                    try {
                        int p = Integer.parseInt(text);
                        if (p >= 0 && p <= 65535) writeLines("hub_port", Arrays.asList(Integer.toString(p)));
                    } catch (NumberFormatException ignored) {
                        // (not a number: unchanged)
                    }
                }), false);
    }

    // ---- Saves (SaveFiles; as the MH Rise port's) -------------------------------------------------------------------------

    static String saveMessage;  // what the last export or failed import said (the menu comes back with it)

    private void buildSaves() {
        if (folder == null) {
            note(tr("Pick the game folder first.", "请先选择游戏目录。"));
            return;
        }
        if (saveMessage != null) {
            note(saveMessage);
            saveMessage = null;
        }
        header(tr("This save", "当前存档"));
        note(SaveFiles.describe(folder, chinese) + tr(" The port uses the Switch's save files, so an exported save works on "
                + "the Switch (JKSV or Checkpoint), Eden and Yuzu as it is.", "本移植版使用 Switch 存档格式，导出的存档可直接用于 Switch（JKSV 或 Checkpoint）、Eden 和 Yuzu。"));
        action(tr("Export (Switch, Eden)", "导出（Switch、Eden）"), tr("Saves a zip of the save folder.", "将存档目录打包为 ZIP。"), () -> {
            dialog.dismiss();
            activity.exportSave();
        });

        header(tr("Import", "导入"));
        note(tr("Takes the place of this save; the one here is backed up first. The game closes right after, so it can't write "
                + "the old save back.", "先备份当前存档再替换。导入完成后游戏会关闭，避免旧存档被写回。"));
        String[] from = {tr("From a .zip", "从 ZIP 文件"), tr("From a folder", "从文件夹")};
        action(tr("Import a save", "导入存档"), tr("A zip or a folder with the save files: from the Switch (JKSV, Checkpoint), Eden, Yuzu or "
                + "another copy of the port.", "选择含存档文件的 ZIP 或目录：Switch（JKSV、Checkpoint）、Eden、Yuzu 或其他移植版。"),
                () -> dropDown(tr("Import a save", "导入存档"), from, -1, i -> {
                    dialog.dismiss();
                    activity.pickSave(i == 1);
                }));
        List<File> backups = SaveFiles.backups(folder);
        if (!backups.isEmpty()) {
            String[] names = new String[backups.size()];
            for (int i = 0; i < names.length; i++) names[i] = backups.get(i).getName();
            action(tr("Restore a backup", "恢复备份"), tr("The save as it was before an import or restore (the last 10 are kept).",
                    "恢复到导入或还原之前的状态，保留最近 10 个备份。"),
                    () -> dropDown(tr("Restore a backup", "恢复备份"), names, -1, i -> dropDown(tr("Restore the save from ", "从以下备份恢复存档：") + names[i] + "?",
                            new String[] {tr("Keep this one", "保留当前存档"), tr("Restore it", "恢复备份")}, -1, k -> {
                                if (k == 1) {
                                    try {
                                        String done = SaveFiles.restore(folder, backups.get(i));
                                        dialog.dismiss();
                                        activity.saveOver(done);
                                        return;
                                    } catch (java.io.IOException e) {
                                        saveMessage = tr("Couldn't restore it: ", "恢复失败：") + e.getMessage();
                                    }
                                }
                                build();
                            })));
        }
    }

    private void buildDisplay() {
        header(tr("Menu", "菜单"));
        String language = tr("Menu language", "菜单语言");
        int selected = chinese ? 1 : 0;
        row(language, LANGUAGES[selected] + "  ▾", tr("Language for setup and settings.", "首次设置和齿轮菜单使用的语言。"),
                step -> dropDown(language, LANGUAGES, selected, i -> {
                    setChinese(activity, i == 1);
                    dialog.dismiss();
                    new SettingsMenu(activity, cfg).show();
                }), false);
        number(tr("Menu size", "菜单大小"), tr("The size of this menu, on top of what fits your screen.", "本菜单的大小（在适配屏幕的基础上调整）。"), 60, 130, 5, " %", () -> menuScale(activity), v -> {
                    try {
                        activity.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE).edit().putInt(SCALE_KEY, v).apply();
                    } catch (RuntimeException ignored) {
                        // (no preferences: keep the current size)
                    }
                    dialog.dismiss();
                    new SettingsMenu(activity, cfg).show();  // (sizes are fixed at build time, so reopen with the new one)
                });
        action(resetArmed ? tr("Tap again to restore the defaults", "再点一次恢复默认设置") : tr("Restore default settings", "恢复默认设置"),
                tr("Puts every setting of this menu back as it comes: display, graphics, frame generation, performance and "
                        + "debug. Your touch layout, controller bindings and button mapping stay. Some settings need a restart.",
                        "重置显示、图形、帧生成、性能和调试设置。保留触控布局、手柄绑定和按键映射。部分设置重启后生效。"),
                () -> {
                    if (!resetArmed) {
                        resetArmed = true;
                        build();
                        return;
                    }
                    resetArmed = false;
                    ini.reset(SWITCHES);
                    build();
                });
        action(tr("Change game folder", "更换游戏文件夹"),
                tr("Closes the game and opens the start screen, to choose the game files or the data folder again.",
                        "关闭游戏并打开开始界面，以重新选择游戏文件或数据文件夹。"), () -> {
                    BugReport.trigger(folder, CHOOSE_FOLDER, "");  // (a one-shot request the start screen deletes, not a setting)
                    dialog.dismiss();
                    activity.restartGame();
                });

        header(tr("Screen", "屏幕"));
        flag(tr("Stretch to screen", "铺满屏幕"),
                tr("The game's 16:9 picture stretched over the whole screen, as Eden does. Off: the largest 16:9 "
                        + "rectangle that fits, black around it. Applies at once.",
                        "将游戏的 16:9 画面拉伸至整个屏幕，与 Eden 相同。关闭时显示能放下的最大 16:9 画面，其余为黑边。立即生效。"),
                "aspect_stretch", false);
        appToggle(tr("Expand into the cutout", "使用摄像头挖孔区域"),
                tr("Use the strip beside the camera cutout too. Off: Android keeps the picture clear of it. Takes effect on "
                        + "the next start.", "允许游戏延伸到摄像头挖孔旁的区域。关闭时 Android 会避开该区域。下次启动生效。"),
                () -> ini.on("cutout"), v -> ini.setOn("cutout", v));
        flag(tr("Show Android's bars", "显示 Android 系统栏"),
                tr("Keep the status and navigation bars on screen while playing. Off: they're hidden, and a swipe in from "
                        + "the edge brings them back for a moment. Takes effect the next time you come back to the game.", "显示状态栏和导航栏。关闭后仍可从边缘滑动临时显示。下次返回游戏时生效。"),
                SYSTEM_BARS, false);

        header(tr("FPS counter", "帧率计数器"));
        flag(tr("FPS counter", "帧率计数器"), tr("The fps number on the screen.", "在屏幕上显示帧率。"), "sin_fps", true);
        choice(tr("Overlay position", "悬浮窗位置"), tr("Where the counter and the box sit on the screen. Applies at once.", "帧率与指标框在屏幕上的位置。立即生效。"),
                new String[] {tr("Top left", "左上"), tr("Top middle", "上中"), tr("Top right", "右上"),
                        tr("Bottom left", "左下"), tr("Bottom middle", "下中"), tr("Bottom right", "右下")},
                () -> iniInt("hud_pos", 0, 5, 0), v -> ini.set("hud_pos", String.valueOf(v)));
        choice(tr("Overlay size", "悬浮窗大小"), tr("Size of the text in the box. Applies at once.", "指标框的文字大小。立即生效。"),
                new String[] {tr("Small", "小"), tr("Normal", "标准"), tr("Large", "大")},
                () -> iniInt("hud_size", 0, 2, 1), v -> ini.set("hud_size", String.valueOf(v)));
        choice(tr("Overlay layout", "悬浮窗布局"), tr("Vertical: one line per item. Horizontal: all items in one row along the edge, "
                        + "like Winlator's. Applies at once.", "纵向：每项一行。横向：所有项目排成一行。立即生效。"),
                new String[] {tr("Vertical", "纵向"), tr("Horizontal", "横向")},
                () -> iniInt("hud_horizontal", 0, 1, 0), v -> ini.set("hud_horizontal", String.valueOf(v)));
        final int[] opacities = {100, 80, 60, 40, 20, 0};
        choice(tr("Overlay opacity", "悬浮窗不透明度"), tr("How much of the box's background covers the game; the text stays solid. "
                        + "0 leaves only the text. Applies at once.", "指标框背景遮住游戏画面的程度，文字始终不透明。0：仅显示文字。立即生效。"),
                new String[] {"100 %", "80 %", "60 %", "40 %", "20 %", "0 %"}, () -> {
                    final int cur = iniInt("hud_opacity", 0, 100, 100);
                    int best = 0;
                    for (int i = 1; i < opacities.length; i++)
                        if (Math.abs(opacities[i] - cur) < Math.abs(opacities[best] - cur)) best = i;
                    return best;
                }, v -> ini.set("hud_opacity", String.valueOf(opacities[v])));

        header(tr("Performance overlay", "性能监视"));
        note(tr("More lines under the FPS counter, each on its own. With any of them on, the counter becomes a small box "
                + "that also shows how many of the fps are real when frame generation is on. All apply at once.", "在帧率下方显示所选指标。启用帧生成时也会显示实际渲染帧率。立即生效。"));
        flag(tr("Frame time", "帧时间"), tr("How long the game's frames take (ms), and the 1 % low: the fps of its slowest frames, "
                + "which is what you feel as stutter.", "显示每帧耗时（毫秒）及 1% Low 帧率，反映最慢一组帧的表现。"), "no_hud_frametime", true);
        flag(tr("CPU usage", "CPU 占用率"), tr("How much of the phone's CPU the game uses, all cores together.", "游戏使用的 CPU 比例，合计所有核心。"), "no_hud_cpu", true);
        flag(tr("GPU usage", "GPU 占用率"), tr("How busy the GPU is. Only where the phone lets apps read it (many Adreno and MediaTek "
                + "phones do; the others show N/A).", "GPU 的繁忙程度。许多 Adreno 和联发科设备允许读取；无法读取时显示 N/A。"), "no_hud_gpu", true);
        flag(tr("Memory", "内存"), tr("The game's own RAM, then the phone's used / total.", "显示游戏内存，以及设备已用和总内存。"), "no_hud_ram", true);
        flag(tr("Temperature", "温度"), tr("The chip's temperature: the hottest CPU or GPU sensor, in °C (yellow from 70, red "
                + "from 80). Where the phone doesn't let apps read it, how close it is to slowing down from heat instead "
                + "(Android 12 and later; 100 % throttles hard).", "芯片温度：CPU 或 GPU 传感器中最高的读数（°C，70 起为黄色，80 起为红色）。设备不允许读取时，改为显示 Android 12 及以上的热压力（100% 时明显降频）。"),
                "no_hud_heat", true);
        flag(tr("Shaders building", "正在编译着色器"), tr("Pipelines being made in the background right now. Above 0, a new effect or area is "
                + "being prepared: short hitches then are that.", "正在后台构建的管线数量。大于零时正在准备新区域或特效，可能出现短暂停顿。"), "no_hud_shaders", true);

        header(tr("Touch controls drawing", "触控绘制"));
        toggle(tr("Draw controls with the GPU", "使用 GPU 绘制触控按键"),
                tr("The touch controls drawn by the GPU, as Android usually does. Off: drawn by the CPU, which keeps them "
                        + "away from the phone's OpenGL driver; Mali's has crashed there. Off by default on MediaTek "
                        + "and Exynos. Takes effect the next time you start the game.", "开启后使用 Android GPU 绘制触控界面，关闭后使用 CPU。部分 Mali 设备的 OpenGL 驱动可能在此崩溃，联发科和 Exynos 设备默认关闭。下次启动生效。"),
                () -> GameActivity.touchOnGpu(ini) ? 1 : 0, v -> ini.set("touch_gpu", v != 0 ? "1" : "0"));
        choice(tr("Touch controls refresh rate", "虚拟手柄刷新率"),
                tr("How many times a second a moving stick redraws the on-screen controls. Your input reaches the game at "
                        + "once either way; a lower rate leaves more of the GPU (or, drawn by the CPU, a core) to the game. "
                        + "15 by default. Applies at once.", "摇杆移动时虚拟手柄画面每秒的重绘次数。操作输入始终即时发送给游戏，不受此项影响；刷新率越低，留给游戏的 GPU（CPU 绘制时为 CPU）越多。默认 15。立即生效。"),
                new String[] {"15", "30", "60"}, () -> {
                    int fps = GameActivity.touchFps(ini);
                    for (int i = 0; i < GameActivity.TOUCH_FPS.length; i++)
                        if (GameActivity.TOUCH_FPS[i] == fps) return i;
                    return 0;
                }, v -> ini.set("touch_fps", v == 0 ? null : Integer.toString(GameActivity.TOUCH_FPS[v])));
    }

    private void buildGraphics() {
        if (Game.UNREAL) {  // Unreal Engine settings (ue_cvars.cpp): not for an RE Engine game
        header(tr("Game quality", "游戏画质"));
        final String[] levels = {null, "1", "2", "3"};
        choice(tr("Unreal quality", "虚幻画质预设"),
                tr("Lowers the game's own Unreal Engine settings, so it draws less instead of the port shrinking what it "
                        + "draws. Balanced: 75 % resolution, shorter shadows, no ambient occlusion, depth of field or motion "
                        + "blur. Performance: 65 %, one shadow band, no reflections, lighter bloom and view distance. Extreme: "
                        + "50 %, no shadows, fog, reflections or post effects, few GPU particles. Applies within a second.",
                        "降低游戏自身的虚幻引擎设置，让游戏少画内容，而不是由移植层缩小画面。均衡：75% 分辨率，阴影缩短，关闭环境光遮蔽、景深与动态模糊。"
                        + "性能：65%，仅一段阴影，关闭反射，减弱泛光与视距。极限：50%，关闭阴影、雾、反射与后期效果，大幅减少 GPU 粒子。约一秒内生效。"),
                new String[] {tr("Game's own", "游戏默认"), tr("Balanced", "均衡"), tr("Performance", "性能"), tr("Extreme", "极限")},
                () -> {
                    String v = ini.get("ue_calidad");
                    for (int i = 1; i < levels.length; i++)
                        if (levels[i].equals(v == null ? null : v.trim())) return i;
                    return 0;
                }, v -> ini.set("ue_calidad", levels[v]));
        final int[] percents = {0, 100, 90, 80, 75, 67, 60, 50, 40, 33};
        choice(tr("Render resolution", "渲染分辨率"),
                tr("The 3D scene's size inside the game (lighting and post-processing included), upscaled once at the "
                        + "end. The game's own setting changes it with the GPU load (dynamic resolution, often 65 % on a "
                        + "phone); any value here fixes it. Over the preset's. Applies within a second.",
                        "游戏内 3D 场景的渲染尺寸（含光照与后期），最后统一放大。游戏默认会随 GPU 负载动态调整（手机上常为 65%）；"
                        + "选择任一数值即固定。优先于预设。约一秒内生效。"),
                new String[] {tr("Preset's / game's", "按预设/游戏"), "100 %", "90 %", "80 %", "75 %", "67 %", "60 %", "50 %",
                        "40 %", "33 %"},
                () -> {
                    String v = ini.get("ue_resolucion");
                    try {
                        int p = Integer.parseInt(v == null ? "" : v.trim());
                        for (int i = 1; i < percents.length; i++)
                            if (percents[i] == p) return i;
                    } catch (NumberFormatException e) {
                    }
                    return 0;
                }, v -> ini.set("ue_resolucion", v == 0 ? null : Integer.toString(percents[v])));
        final String[] outputs = {null, "100", "83", "67", "50"};
        choice(tr("Output resolution", "输出分辨率"),
                tr("The size of the picture after the 3D scene is upscaled, before the menus and text are drawn on it "
                        + "(r.SecondaryScreenPercentage): the anti-aliasing and the last post-processing passes run at "
                        + "this size, and the menus stay sharp at 1080p. Lower is lighter on the GPU but softer. Applies "
                        + "within a second.",
                        "3D 场景放大后、绘制菜单和文字之前的画面尺寸（r.SecondaryScreenPercentage）：抗锯齿和最后的后期处理以此尺寸运行，"
                        + "菜单和文字仍保持 1080p 清晰。越低 GPU 负担越轻，但画面越柔和。约一秒内生效。"),
                new String[] {tr("Preset's / game's", "按预设/游戏"), "1080p", "900p", "720p", "540p"},
                () -> {
                    String v = ini.get("ue_salida");
                    for (int i = 1; i < outputs.length; i++)
                        if (outputs[i].equals(v == null ? null : v.trim())) return i;
                    return 0;
                }, v -> ini.set("ue_salida", outputs[v]));
        }

        header(tr("Shadows", "阴影"));
        flag(tr("Shadows", "阴影"),
                tr("All of them: characters, Aragami and scenery. Off, the shadow maps aren't drawn: less work for a weak "
                        + "GPU. Applies at once.", "全部阴影：角色、荒神和场景。关闭后不绘制阴影贴图，可减轻弱 GPU 的负担。立即生效。"),
                "sin_sombras", true);
        flag(tr("Dynamic shadows", "动态阴影"),
                tr("The moving ones: the player, allies and Aragami. Off, only the scenery casts shadows, and the shadow "
                        + "passes skip every animated model (about 4 in 10 of their draws). Applies at once.",
                        "会动的阴影：玩家、同伴和荒神。关闭后只有场景投射阴影，阴影绘制会跳过所有带动画的模型（约四成的阴影绘制）。立即生效。"),
                "sin_sombras_dinamicas", true);
        exclusive(tr("Shadow quality", "阴影质量"),
                tr("The size of the shadow maps (three of 1024x1024), as a share of the game's own. "
                        + "Lower: softer shadow edges and fewer pixels to fill; the number of objects drawn stays (see Shadow distance). "
                        + "Takes effect on the next start.",
                        "阴影贴图的尺寸（三张 1024×1024），相对于游戏原始尺寸。降低后阴影边缘更柔和，阴影绘制的 GPU 负载更低。下次启动生效。"),
                new String[] {tr("Default (100 %)", "默认（100%）"), tr("Medium (75 %)", "中（75%）"), tr("Low (50 %)", "低（50%）"),
                        tr("Lowest (25 %)", "最低（25%）")},
                new String[] {null, "sombras_media", "sombras_baja", "sombras_minima"});
        exclusive(tr("Shadow distance", "阴影距离"),
                tr("How far from the camera things cast shadows. The game splits its shadows into three bands by distance; "
                        + "most of their cost is the number of objects drawn into them, and the middle and far bands hold most "
                        + "of those. Shorter: past the kept bands "
                        + "nothing is shadowed. Far more savings than Shadow quality, which only shrinks the picture. Applies "
                        + "at once.", "物体投射阴影的距离。游戏按距离把阴影分成三段；阴影的主要开销是绘入其中的物体数量，而中段和远段占了大部分。缩短后，超出保留段落的地方没有阴影。比阴影质量（只缩小阴影图）节省得多。立即生效。"),
                new String[] {tr("Full (3 bands)", "完整（三段）"), tr("Medium (2 bands)", "中（两段）"), tr("Short (nearest only)", "短（仅最近）")},
                new String[] {null, "sombras_dos_cascadas", "sombras_una_cascada"});
        flag(tr("Far shadows at half rate", "远处阴影半速更新"),
                tr("The far band of shadows (more than half of the shadow work) is redrawn every other frame "
                        + "and kept in between. Near shadows stay every frame. Far shadows can lag a frame behind a quick "
                        + "camera turn. Only with Shadow distance at Full. Applies at once.",
                        "远段阴影（超过一半的阴影开销）隔帧重绘，中间沿用上一帧。近处阴影仍每帧更新。快速转动镜头时远处阴影可能滞后一帧。仅在阴影距离为完整时有效。立即生效。"),
                "sombras_lejanas_alternas", false);

        header(tr("Picture", "图像"));
        final String[] caps = {null, "fps_20", "fps_25", "fps_40", "fps_45", "60fps"};
        choice(tr("FPS limit", "帧率上限"),
                tr("The game measures how long each frame takes, so at any of these it runs at its normal speed: fewer fps "
                        + "save GPU, heat and battery with no slow motion. 30 is the console's. 40 is even on 120 Hz screens; "
                        + "on a 60 Hz one, 40 and 45 judder a little. At 60 most phones settle between 40 and 50 in town. "
                        + "Applies at once.",
                        "游戏会测量每帧耗时，因此在这些帧率下都以正常速度运行：降低帧率可节省 GPU、发热和电量，不会变慢。30 为主机原帧率。40 帧适合 120 Hz 屏，在 60 Hz 屏上 40 和 45 帧可能轻微抖动。设为 60 时多数手机在城镇中为 40 到 50 帧。立即生效。"),
                new String[] {tr("30 (the console's)", "30（主机默认）"), "20", "25", "40", "45", "60"}, () -> {
                    for (int i = caps.length - 1; i > 0; i--)
                        if (has(caps[i])) return i;
                    return 0;
                }, v -> {
                    for (int i = 1; i < caps.length; i++) put(caps[i], i == v);
                });
        flag(tr("FSR upscaling", "FSR 超分辨率"),
                tr("AMD FSR 1 takes the game's picture to the screen sharper than a plain scale. It steps down by itself when "
                        + "the GPU is short of time. Off: linear scaling, a little cheaper. Applies at once.",
                        "使用 AMD FSR 1 将游戏画面放大至屏幕，比普通缩放更清晰。GPU 时间不足时会自动降级。关闭后采用开销较低的线性缩放。立即生效。"),
                "sin_fsr", true);
        choice(tr("Picture filter", "画面滤镜"),
                tr("A look over the whole picture. Balanced: a little sharper and livelier. Sharpen: detail only. "
                        + "Clarity: local contrast for the game's soft look. Vivid: stronger colour. Cinematic: soft "
                        + "highlights, film tones. Bright: lifted shadows. Warm, Cool: colour temperature. Cartoon: flat "
                        + "shading with ink outlines. Made not to flicker in motion, and applied to frame generation's frames "
                        + "too. Nothing when Off. Applies at once.",
                        "整体画面风格。均衡：略微锐利、色彩更生动。锐化：只增强细节。清晰：增强局部对比，改善画面偏软。鲜艳：更浓的色彩。"
                        + "电影：柔和高光与电影色调。明亮：提亮暗部。暖色、冷色：色温。卡通：平涂色块加描边。运动中不闪烁，补帧画面同样生效。"
                        + "关闭时无开销。立即生效。"),
                new String[] {tr("Off", "关闭"), tr("Balanced", "均衡"), tr("Sharpen", "锐化"), tr("Clarity", "清晰"),
                        tr("Vivid", "鲜艳"), tr("Cinematic", "电影"), tr("Bright", "明亮"), tr("Warm", "暖色"),
                        tr("Cool", "冷色"), tr("Cartoon", "卡通")}, () -> {
                    String v = ini.get("picture_filter");
                    if (v == null) {
                        int o = number(ini.get("filter"), 0);
                        return o >= 1 && o < OLD_FILTERS.length ? OLD_FILTERS[o] : 0;
                    }
                    int n = number(v, 0);
                    return n >= 0 && n < FILTER_COUNT ? n : 0;
                }, v -> {
                    ini.set("filter", null);
                    ini.set("picture_filter", Integer.toString(v));
                });
        choice(tr("Filter strength", "滤镜强度"),
                tr("How strong the picture filter is. Applies at once.", "画面滤镜的强度。立即生效。"),
                new String[] {tr("Light", "弱"), tr("Medium", "中"), tr("Strong", "强")}, () -> {
                    String v = ini.get("filter_strength");
                    int n = 65;
                    try { n = v == null ? 65 : Integer.parseInt(v.trim()); } catch (NumberFormatException e) { n = 65; }
                    return n < 50 ? 0 : n < 85 ? 1 : 2;
                }, v -> ini.set("filter_strength", v == 1 ? null : v == 0 ? "35" : "100"));
        exclusive(tr("Texture filtering", "纹理过滤"),
                tr("Anisotropic filtering keeps textures sharp on the ground and walls seen at an angle. 16x is this port's "
                        + "default; 4x is a little lighter; off is the console's look. For new textures: reopen the game to see "
                        + "it everywhere.", "各向异性过滤让倾斜视角下的地面和墙面纹理保持清晰。16x 为默认；4x 略轻；关闭为主机原画面。对新加载的纹理生效，重启游戏后全部生效。"),
                new String[] {"16x", "4x", tr("Off", "关")}, new String[] {null, "af_4x", "sin_af"});
        buildReShade();
        if (gpu == null) gpu = GpuInfo.read(folder);
        header(tr("Textures", "纹理"));
        exclusive(tr("Texture quality", "纹理质量"),
                tr("How sharp the game's textures are up close. Medium and Low skip their largest one or two sizes (never "
                        + "below 256 pixels): those aren't loaded, unpacked or sent to the GPU, so streaming in new areas costs "
                        + "less CPU and the GPU reads less memory. Applies to textures as they load; restart for all of them.",
                        "游戏纹理近看的清晰度。中和低会跳过最大的一到两级尺寸（不低于 256 像素）：这些不会被加载、解压或送到 GPU，进入新区域时 CPU 负担更低，GPU 读取的内存更少。对之后加载的纹理生效；重启后全部生效。"),
                new String[] {tr("High", "高"), tr("Medium", "中"), tr("Low", "低")},
                new String[] {null, "texturas_media", "texturas_baja"});
        if (gpu.noBc()) {
            note(tr("This GPU can't read the game's BC textures (Mali on MediaTek and Exynos, PowerVR…), so the port "
                    + "unpacks them as they load.", "此 GPU 无法读取游戏的 BC 纹理（联发科与 Exynos 的 Mali、PowerVR 等），移植版会在加载时将其解压。"));
            flag(tr("Textures as ASTC", "使用 ASTC 纹理"),
                    tr("Keeps them compressed as ASTC, which this GPU reads, instead of unpacking them to 4-8 times their "
                            + "size: less memory and less memory traffic every frame. Most convert straight across; the rest "
                            + "are encoded in the background the first time (shown slightly blurry until done) and kept in a "
                            + "cache in the app's storage for later loads. Off: unpacked, sharper on the first load, more "
                            + "memory. Restart the game to apply.",
                            "将其保持为此 GPU 可读取的 ASTC 压缩格式，而不是解压为 4-8 倍大小：占用内存更少，每帧的内存带宽也更低。"
                                    + "大部分可直接转换；其余首次在后台编码（完成前略显模糊），并保存在应用存储的缓存中供之后使用。"
                                    + "关闭后改为解压，首次加载更清晰但占用更多内存。重启游戏生效。"),
                    "no_bc_astc", true);
            action(tr("Clear the ASTC cache", "清除 ASTC 缓存"),
                    tr("Deletes the encoded textures (", "删除应用内已编码的纹理（") + astcCacheSize()
                            + tr(") from the app's storage. They're encoded again as they load. Uninstalling the app deletes "
                                    + "them too.", "）。之后加载时会重新编码；卸载应用也会删除它们。"),
                    () -> {
                        clearAstcCache();
                        build();
                    });
        }
    }

    // The ASTC cache (runtime: nvn/astc.cpp): in the app's files folder, or the data folder with astc_cache_in_data_folder
    private File[] astcCacheDirs() {
        return new File[] {new File(activity.getFilesDir(), "astc_cache"), folder != null ? new File(folder, "astc_cache") : null};
    }

    private String astcCacheSize() {
        long bytes = 0;
        for (File dir : astcCacheDirs()) {
            File[] files = dir != null ? dir.listFiles() : null;
            if (files != null)
                for (File f : files) bytes += f.length();
        }
        return String.format(java.util.Locale.ROOT, "%.0f MB", bytes / 1048576.0);
    }

    private void clearAstcCache() {
        for (File dir : astcCacheDirs()) {
            File[] files = dir != null ? dir.listFiles() : null;
            if (files != null)
                for (File f : files) f.delete();
        }
    }

    private GpuInfo gpu;  // the GPU the game last started on (gpu.txt): options for that GPU only

    // ---- GPU driver (Drivers, DriverActivity; runtime/src/nnsdk/nvn/driver.cpp, from MH Rise's port) ----------------------

    private static String sessionDriver;  // the driver the game started with (it can't change until the next start)
    private static boolean sessionDriverRead;

    private void buildDriver() {
        if (!sessionDriverRead) {
            sessionDriverRead = true;
            sessionDriver = Drivers.chosen(activity);
        }
        String failed = Drivers.takeFailure(activity);
        if (failed != null) note(tr("The last driver didn't work (", "上次选择的驱动加载失败（") + failed + tr("): the system's is in use.", "），当前使用系统驱动。"));
        header(tr("GPU driver", "GPU 驱动"));
        note(tr("The phone's own driver, or one you add from a .zip (meta.json and the .so, as for AdrenoTools: Turnip and "
                + "the like). Adreno (Snapdragon) only, at your own risk. A change takes effect the next time the game "
                + "starts; if the game can't draw with the new one, it goes back to the system's by itself.", "使用系统驱动，或从包含 meta.json 和 .so 文件的 AdrenoTools 驱动压缩包导入 Turnip 等驱动。自定义驱动仅支持 Adreno，风险自负。下次启动生效；若无法绘制，将自动恢复系统驱动。"));
        java.util.List<Drivers.Driver> drivers = Drivers.list(activity);
        String chosen = Drivers.chosen(activity);
        String[] names = new String[drivers.size() + 1];
        names[0] = tr("System driver", "系统驱动");
        int current = 0;
        for (int i = 0; i < drivers.size(); i++) {
            Drivers.Driver d = drivers.get(i);
            names[i + 1] = d.name + (d.detail.isEmpty() ? "" : " (" + d.detail + ")");
            if (d.dir.getName().equals(chosen)) current = i + 1;
        }
        final int now = current;
        row(tr("Driver in use", "使用的驱动"), names[now], tr("The one the game uses from its next start.", "下次启动游戏时加载此驱动。"),
                x -> dropDown(tr("Driver in use", "使用的驱动"), names, now, v -> {
                    try {
                        Drivers.choose(activity, v == 0 ? null : drivers.get(v - 1).dir);
                    } catch (java.io.IOException e) {
                        android.widget.Toast.makeText(activity, tr("Couldn't save it: ", "保存失败：") + e.getMessage(),
                                android.widget.Toast.LENGTH_LONG).show();
                    }
                    build();
                }), false);
        action(tr("Add or remove drivers", "添加或移除驱动"),
                tr("Opens the driver list: add a driver's zip, pick one, delete one.", "打开驱动列表：添加驱动压缩包、选择或删除驱动。"), () -> {
                    dialog.dismiss();
                    activity.startActivity(new android.content.Intent(activity, DriverActivity.class)
                            .putExtra(DriverActivity.FROM_GAME, true));
                });
        boolean changed = chosen == null ? sessionDriver != null : !chosen.equals(sessionDriver);
        if (changed) {
            note(tr("The game keeps the driver it started with. Close it and open the app again to use the new one.", "本次游戏仍在使用启动时的驱动。重启应用可使用新选择的驱动。"));
            action(tr("Close the game", "关闭游戏"), tr("Closes the app now, so the next start uses the chosen driver.", "关闭应用，下次启动时使用所选驱动。"), () -> {
                activity.finishAffinity();
                android.os.Process.killProcess(android.os.Process.myPid());
            });
        }

        header(tr("Driver environment", "驱动环境变量"));
        note(tr("Settings for the GPU driver itself, as NAME=value, set before it starts (on the next start). Mesa's drivers "
                + "read them: Turnip (TU_DEBUG, FD_DEV_FEATURES). The phone's own drivers ignore them.",
                "按 NAME=value 格式设置，下次驱动启动前生效。Mesa 驱动（Turnip）支持 TU_DEBUG、FD_DEV_FEATURES 等变量，设备原厂驱动会忽略。"));
        if (turnip(activity)) {  // (Turnip's own variables, only while a Turnip driver is the one chosen)
            envToken(tr("Turnip: no LRZ", "Turnip：禁用 LRZ"), tr("TU_DEBUG=nolrz. Turns off Turnip's low-resolution depth test, which culls whole "
                    + "blocks of the screen. Try it if blocks of the picture flash black.", "TU_DEBUG=nolrz。关闭按块剔除的低分辨率深度测试，可用于排查画面局部黑闪。"), "TU_DEBUG", "nolrz");
            envToken(tr("Turnip: system memory rendering", "Turnip：系统内存渲染"), tr("TU_DEBUG=sysmem. Draws straight to memory instead of in the "
                    + "GPU's on-chip tiles. Slower; for flicker or flashing on new Adreno GPUs.", "TU_DEBUG=sysmem。直接渲染到系统内存，通常较慢，可用于排查新款 Adreno 上的闪烁。"), "TU_DEBUG", "sysmem");
            envToken(tr("Turnip: no UBWC", "Turnip：禁用 UBWC"), tr("TU_DEBUG=noubwc. No compression on any image.", "TU_DEBUG=noubwc。关闭所有图像的 UBWC 压缩。"), "TU_DEBUG", "noubwc");
            envToken(tr("Turnip: UBWC flag hint", "Turnip：UBWC 标志提示"), tr("FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1. Reported to stop screen "
                    + "flicker with some Adreno 8xx Turnip builds.", "FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1。部分 Adreno 8xx 的 Turnip 版本可借此消除闪烁。"), "FD_DEV_FEATURES", "enable_tp_ubwc_flag_hint=1");
        } else {
            note(tr("Turnip's switches show here while a Turnip driver is chosen.", "选择 Turnip 驱动后，此处会显示它的选项。"));
        }
        java.util.List<String> env = ini.env();
        for (int i = 0; i < env.size(); i++) {
            final int k = i;
            row(env.get(i), tr("Remove", "移除"), tr("Tap to remove this variable.", "点按移除此变量。"), v -> {
                java.util.List<String> l = ini.env();
                if (k < l.size()) l.remove(k);
                ini.setEnv(l);
                build();
            }, false);
        }
        action(tr("Add variable", "添加变量"), tr("Any driver variable, as NAME=value.", "按 NAME=value 格式输入驱动环境变量。"),
                () -> new TextPrompt(activity, chinese).show(tr("Add variable", "添加变量"), "NAME=value", "", "", 0, 256, false,
                        false, text -> {
                            if (text != null) {
                                int eq = text.indexOf('=');
                                if (eq > 0) setEnv(text.substring(0, eq).trim(), text.substring(eq + 1).trim());
                            }
                            build();
                        }));
    }

    // Is the driver chosen in DriverActivity a Turnip (Mesa's freedreno library, or a folder named for it)?
    static boolean turnip(android.content.Context c) {
        try {
            java.util.List<String> l = java.nio.file.Files.readAllLines(new File(new File(c.getFilesDir(), "drivers"), "elegido").toPath());
            if (l.size() < 2) return false;
            String folder = l.get(0).toLowerCase(java.util.Locale.ROOT), library = l.get(1).toLowerCase(java.util.Locale.ROOT);
            return library.contains("freedreno") || folder.contains("turnip");
        } catch (java.io.IOException | RuntimeException e) {
            return false;  // (the system's driver)
        }
    }

    private String envValue(String name) {
        for (String l : ini.env())
            if (l.startsWith(name + "=")) return l.substring(name.length() + 1);
        return null;
    }

    private void setEnv(String name, String value) {
        java.util.List<String> l = ini.env();
        l.removeIf(x -> x.startsWith(name + "="));
        if (value != null && !value.isEmpty()) l.add(name + "=" + value);
        ini.setEnv(l);
    }

    // One option of a comma-separated variable (TU_DEBUG=nolrz,sysmem), or a whole NAME=value, as a toggle
    private void envToken(String title, String help, String name, String token) {
        final boolean list = !token.contains("=");
        toggle(title, help, () -> {
            String v = envValue(name);
            if (v == null) return 0;
            return (list ? Arrays.asList(v.split(",")).contains(token) : v.equals(token)) ? 1 : 0;
        }, on -> {
            String v = envValue(name);
            if (!list) {
                setEnv(name, on != 0 ? token : null);
            } else {
                java.util.List<String> parts = new java.util.ArrayList<>();
                if (v != null) for (String p : v.split(",")) if (!p.isEmpty() && !p.equals(token)) parts.add(p);
                if (on != 0) parts.add(token);
                setEnv(name, String.join(",", parts));
            }
            build();
        });
    }

    private void buildFrameGen() {
        header(tr("Frame generation", "帧生成"));
        note(tr("Made-up frames between the game's, for smoother motion; the game itself keeps its pace. The built-in "
                + "generator needs nothing; Lossless Scaling's needs your own Lossless.dll, from the Lossless Scaling you own "
                + "on Steam.", "在游戏帧之间生成画面，让动作更流畅，游戏本身速度不变。内置算法无需任何文件；Lossless Scaling 算法需要你自己在 Steam 上购买的 Lossless Scaling 中的 Lossless.dll。"));
        final boolean lossless = GameActivity.hasLosslessDll(activity, folder);
        flag(tr("Frame generation", "帧生成"),
                tr("On: made-up frames between the game's. Needs Graphics → FPS limit at 30 or lower: every picture shown "
                        + "takes a screen refresh, so at 60 on a 60 Hz screen there's no room and nothing is made. Best with 30 "
                        + "and a 60 Hz or faster screen. Applies within a second.",
                        "开启后在游戏帧之间插入生成帧。需要将 图形 → 帧率上限 设为 30 或更低：每张画面都占用一次屏幕刷新，60 Hz 屏幕上限 60 时没有空间生成。最适合 30 帧配合 60 Hz 或更高刷新率的屏幕。一秒内生效。"),
                "lsfg", false);
        final boolean builtin = !lossless || has("fg_builtin");
        choice(tr("Generator", "帧生成算法"),
                lossless ? tr("Built-in: the port's own, light, on any GPU. Lossless Scaling: sharper, heavier on the GPU, with "
                                + "its Performance mode for weaker phones. Applies at once.",
                                "内置：本移植自带，轻量，适用于各种 GPU。Lossless Scaling：更清晰，GPU 开销更大，弱机可用其性能模式。立即生效。")
                         : tr("Built-in: the port's own, light, on any GPU. Import Lossless.dll below to choose Lossless "
                                + "Scaling's.", "内置：本移植自带，轻量，适用于各种 GPU。在下方导入 Lossless.dll 后可选择 Lossless Scaling 算法。"),
                lossless ? new String[] {tr("Built-in", "内置"), "Lossless Scaling"} : new String[] {tr("Built-in", "内置")},
                () -> lossless && !has("fg_builtin") ? 1 : 0, k -> {
                    if (!lossless) return;
                    put("fg_builtin", k == 0);
                    build();  // (Performance mode shows only for Lossless Scaling)
                });
        exclusive(tr("Target", "目标帧率"),
                tr("Off: one made-up frame between each two real ones (30 → 60). With a target it works like Lossless Scaling's "
                        + "adaptive mode: as many as it takes to reach it, as a fraction (25 real fps to 60 is 2.4x: real frames "
                        + "take turns getting 2 or 3). The screen is switched to its fastest refresh rate; it never goes past it. "
                        + "Each extra frame costs GPU time. Applies at once.",
                        "关闭：每两帧真实画面之间插入一帧（30 → 60）。设定目标后与 Lossless Scaling 的自适应模式相同：按需插帧，倍数可为小数（真实 25 帧到 60 帧为 2.4 倍，真实帧轮流插入 2 或 3 帧）。屏幕会切换到最高刷新率，且不会超过它。每多插一帧都会占用 GPU。立即生效。"),
                new String[] {tr("Off (2x)", "关闭（2 倍）"), "60 fps", "90 fps", "120 fps"},
                new String[] {null, "fg_target_60", "fg_target_90", "fg_target_120"});
        exclusive(tr("Motion quality", "运动质量"),
                tr("How finely it follows motion between frames. Quarter: the lightest, fits next to the game in open areas. "
                        + "Half and Full: sharper with less smearing, and more GPU time for each made-up frame. Applies at once.",
                        "帧间运动追踪的精细程度。四分之一：最轻，开放区域也能与游戏一起运行。一半和完整：更清晰、拖影更少，但每个生成帧需要更多 GPU 时间。立即生效。"),
                new String[] {tr("Quarter", "四分之一"), tr("Half", "一半"), tr("Full", "完整")},
                new String[] {null, "lsfg_flujo_50", "lsfg_flujo_100"});
        if (!builtin)
            flag(tr("Performance mode", "性能模式"),
                    tr("Lossless Scaling's lighter mode: its frames made at 3/4 of the picture, less GPU time for each, a "
                            + "little softer. Applies at once.", "Lossless Scaling 的轻量模式：以 3/4 分辨率生成帧，每帧 GPU 开销更低，画面稍软。立即生效。"),
                    "lsfg_media", false);
        flag(tr("Load guard", "负载保护"),
                tr("Off (like Rise): frame generation keeps going when real frames run late, so the picture stays smooth. "
                        + "On: it pauses for a few seconds after several late frames to give the game the GPU back.",
                        "关闭（与 Rise 相同）：真实帧延迟时帧生成继续工作，画面保持流畅。开启：连续数帧延迟后暂停几秒，把 GPU 让给游戏。"),
                "lsfg_guarda", false);
        header("Lossless Scaling");
        note(GameActivity.losslessDll(activity).isFile() ? tr("Lossless.dll: imported.", "Lossless.dll：已导入。")
                     : lossless ? tr("Lossless.dll: found in Download or the data folder.", "Lossless.dll：已在 Download 或数据文件夹中找到。")
                                : tr("Lossless.dll: not found. The built-in generator is used.", "Lossless.dll：未找到，使用内置算法。"));
        action(tr("Import Lossless.dll", "导入 Lossless.dll"),
                tr("Copies the DLL into the app's own storage. Only its shaders are read; it never runs. Lossless.dll in "
                        + "your Download folder works too. Restart the game after importing.",
                        "将 DLL 复制到应用自身的存储空间。只读取其中的着色器，不会运行它。放在 Download 文件夹中的 Lossless.dll 也可以使用。导入后请重启游戏。"), () -> {
                    dialog.dismiss();
                    activity.importLosslessDll();
                });
    }

    private void buildPerformance() {
        header(tr("GPU work", "GPU 负载"));
        flag(tr("Skip the depth pre-pass", "跳过深度预处理"),
                tr("The game draws every object's depth once before drawing it in colour, so hidden pixels aren't shaded "
                        + "twice. Mali and Adreno already reject those themselves, so on a phone this mostly costs time: "
                        + "about 300-500 draws a frame (several ms of CPU and GPU). On: skipped, and the colour pass tests "
                        + "depth itself. The game also builds its on-screen shadows from that depth, so this turns shadows off too (the "
                        + "shadow map isn't drawn either, saving that work as well). If something flickers or shows through "
                        + "walls, turn it off. Applies at once.",
                        "游戏会先绘制所有物体的深度，再绘制颜色，以免被遮挡的像素被着色两次。Mali 与 Adreno 本身已能剔除这些像素，因此在手机上这一步主要是额外开销：每帧约 300-500 次绘制（数毫秒的 CPU 与 GPU）。开启后跳过，由颜色阶段自行进行深度测试。游戏的屏幕阴影也由这份深度生成，因此会一并关闭阴影（阴影贴图也不再绘制，同样省下这部分开销）。若出现闪烁或穿墙显示请关闭。立即生效。"),
                "sin_prepase", false);
        flag(tr("Skip empty GPU barriers", "跳过空 GPU 屏障"),
                tr("Many of the GPU's full stops in a frame come right after another one with nothing in between, and still "
                        + "make the GPU wait and flush. On: those are skipped (less waiting, a little less heat). Off by "
                        + "default: if graphics glitch with it on, turn it off. Applies at once.",
                        "帧中许多 GPU 完全屏障紧跟在另一个屏障之后，中间没有任务，却仍让 GPU 等待并刷新缓存。开启后跳过这些屏障（等待更少，发热略低）。默认关闭，若开启后画面异常请关闭。立即生效。"),
                "barreras_justas", false);
        flag(tr("Lighter GPU barriers", "更轻的 GPU 屏障"),
                tr("Many of the game's GPU stops only ask the GPU to finish drawing pixels before drawing more, or only clear "
                        + "caches. On: those wait for the pixel work only instead of the whole GPU, or are dropped (less "
                        + "waiting, a little less heat). Off by default: if graphics glitch with it on, turn it off. Applies at once.",
                        "游戏的许多 GPU 屏障只要求先画完像素，或只清理缓存。开启后这些屏障只等待像素部分而非整个 GPU，或直接跳过（等待更少，发热略低）。默认关闭，若开启后画面异常请关闭。立即生效。"),
                "barrier_bits", false);
        flag(tr("Async shaders", "异步着色器"),
                tr("A shader the game hasn't used before is translated in the background, and what needs it shows a moment "
                        + "late the first time. Off: the game stops until it's translated (a short freeze).",
                        "后台翻译首次出现的着色器，对应物体可能稍晚显示。关闭后游戏会等待翻译完成（短暂卡顿）。"),
                "sin_aplazar_graficos", true);
        header(tr("Performance", "性能"));
        flag(tr("Shader warm-up", "着色器预热"),
                tr("At start-up, builds the pipelines the game used before (the shader cache in the data folder), so new "
                        + "areas and effects stutter less. Off: a faster start, more hitches the first time. Takes effect on "
                        + "the next start.", "启动时预先构建游戏以前使用过的管线（数据文件夹中的着色器缓存），减少新区域和特效的卡顿。关闭：启动更快，但首次出现时卡顿更多。下次启动生效。"),
                "sin_precalentado", true);
        flag(tr("Driver shader cache", "驱动着色器缓存"),
                tr("Reuses the GPU driver's compiled shaders (pipelines.bin) from the last start. Off: everything is "
                        + "compiled again each start (longer loading). Turn it off if shaders look broken only after a "
                        + "restart. Takes effect on the next start.",
                        "重复使用上次启动时 GPU 驱动编译好的着色器（pipelines.bin）。关闭：每次启动重新编译（加载更久）。若重启后着色器才出错，请关闭此项。下次启动生效。"),
                "no_driver_cache", true);
        flag(tr("Background pipeline building", "后台构建管线"),
                tr("New pipelines are built on other cores while the game goes on: a short pop-in instead of a hitch. Off: "
                        + "the game waits for each one. Takes effect on the next start.", "新管线在其他核心上构建，游戏继续运行：以短暂的延迟显示代替卡顿。关闭：游戏等待每个管线构建完成。下次启动生效。"),
                "sin_pipelines_async", true);
        exclusive(tr("Pipeline worker threads", "管线编译线程数"),
                tr("Threads that build new pipelines in the background: some on the slow cores always, the rest only help "
                        + "when many wait (a new area or a battle's effects). More: effects show up sooner the first time; "
                        + "fewer: less heat. Takes effect on the next start.",
                        "后台构建新管线的线程：一部分始终在小核上运行，其余仅在排队较多时（新区域或战斗特效）协助。更多：特效首次出现更快；更少：发热更低。下次启动生效。"),
                new String[] {tr("4 (default: 2 + 2 helpers)", "4（默认：2 + 2 辅助）"), "1", "2", tr("3 (2 + 1 helper)", "3（2 + 1 辅助）"),
                        tr("6 (2 + 4 helpers)", "6（2 + 4 辅助）")},
                new String[] {null, "pipeline_threads_1", "pipeline_threads_2", "pipeline_threads_3", "pipeline_threads_6"});
        flag(tr("Asynchronous presentation", "异步呈现"),
                tr("Puts each finished frame on screen from a thread of its own (like Eden's setting), so the game starts "
                        + "the next frame instead of waiting for the screen. Can give a few fps back on a busy phone. Off by "
                        + "default: if the picture stutters or tears with it, turn it off. Applies at once.",
                        "使用独立线程呈现已完成的帧，让游戏提前开始下一帧，不必等待屏幕。繁忙时可提高几帧。默认关闭；若出现卡顿或撕裂请关闭。立即生效。"),
                "async_present", false);
        flag(tr("GPU texture unswizzle", "GPU 纹理重排"),
                tr("Switch textures are stored in a tiled order, and each one is put back in plain rows before the GPU gets "
                        + "it. On: the GPU does that instead of the CPU, which then only copies each texture as it is, so "
                        + "loading an area or a monster stutters less (like Eden's option). Off by default until it's been "
                        + "tried on more phones. Applies at once.",
                        "使用 GPU 将 Switch 的分块纹理重排为行布局，CPU 只需复制原始数据，可减轻加载区域或怪物时的卡顿（类似 Eden 的选项）。默认关闭，立即生效。"),
                "gpu_unswizzle", false);
        if (GameActivity.adreno()) {
            toggle(tr("GPU boost (Adreno)", "GPU 加速（Adreno）"),
                    tr("Keeps the Adreno at its top clock while the game is open (libadrenotools' turbo, no root needed), "
                            + "so it doesn't slow down between frames. Hotter and more battery; the phone still throttles "
                            + "when it gets too hot. Turned off when you leave the game. Applies at once.",
                            "通过 libadrenotools 在前台保持 Adreno 最高频率，无需 root。会增加发热与耗电，过热时仍会降频。离开游戏时关闭。立即生效。"),
                    () -> ini.on("adreno_turbo") ? 1 : 0, v -> {
                        ini.set("adreno_turbo", v != 0 ? "1" : null);
                        activity.refreshTurbo();
                    });
        }
        flag(tr("Pin threads to fast cores", "线程绑定大核"),
                tr("The game's busiest threads stay on the phone's fastest cores. Turn it off if the phone heats up a lot or "
                        + "Android complains. Takes effect on the next start.", "游戏最繁忙的线程固定在手机最快的核心上。如果手机严重发热或系统报错可以关闭。下次启动生效。"),
                "sin_afinidad", true);
        flag(tr("Hardware video decoding", "硬件视频解码"),
                tr("Cutscene videos decoded by the phone's video hardware instead of the CPU. Lighter on the CPU; on some "
                        + "phones the first frame of a video showed black. Takes effect on the next video.", "过场视频使用手机的视频硬件解码而不是 CPU。CPU 负担更小；部分手机视频第一帧会显示黑屏。下一个视频生效。"),
                "video_hw", false);
        shaderPack();
    }

    // The shader pack (ShaderPack, program.cpp): the game's compute shaders, kept as they're first used and translated
    // again in the background when the cache starts over (a new build, a new phone), and the caches to carry along
    private void shaderPack() {
        header(tr("Memory", "内存"));
        flag(tr("Performance hints", "性能提示"),
                tr("Tells Android how long each frame should take and how much work it took, so it raises the clocks in "
                        + "time instead of letting them drop on every wait (Android 13 or newer). Usually a steadier pace. "
                        + "Applies at once.", "向 Android 13 及以上报告每帧的目标和实际耗时，帮助系统及时调频，使帧间隔更稳定。立即生效。"),
                "no_adpf", true);
        flag(tr("Low memory", "低内存模式"),
                tr("Smaller caches, as on a phone with less than 5 GB (it's already like that there). Takes effect on the "
                        + "next start.", "减小缓存。内存不足 5 GB 的设备默认启用。下次启动生效。"),
                "low_memory", false);
        exclusive(tr("Memory saver", "内存回收"),
                tr("For phones where Android closes the game after a while (\"killed by Android's low memory killer\" "
                        + "at the next start). When free memory drops below the first number, textures nothing has drawn for "
                        + "20 seconds are let go; below the second, it checks four times as often and lets go of those unused "
                        + "for 3 seconds, smaller ones too (an area change leaves the old area's). They're loaded again when "
                        + "needed: a short hitch then. Strong for phones with many apps open or 6 GB or less. Applies at once.",
                        "适用于游戏运行一段时间后被系统关闭的手机（下次启动时提示“被 Android 低内存清理关闭”）。可用内存低于第一个数值时，释放 20 秒内未使用的纹理；"
                                + "低于第二个数值时，检查频率提高四倍，并释放 3 秒内未使用的纹理（包括较小的纹理，例如切换区域后旧区域的纹理）。需要时重新加载，届时可能短暂卡顿。"
                                + "后台应用较多或内存 6 GB 及以下的手机建议选“强”。立即生效。"),
                new String[] {tr("Off", "关闭"), tr("Light (800 MB)", "轻（800 MB）"),
                        tr("Balanced (800 MB, then 550 MB)", "均衡（800 MB，再到 550 MB）"),
                        tr("Strong (1200 MB, then 800 MB)", "强（1200 MB，再到 800 MB）")},
                new String[] {null, "memory_saver", "memory_saver_balanced", "memory_saver_strong"});
        header(tr("Shader pack", "着色器包"));
        if (folder == null) return;
        ShaderPack.Info pack = ShaderPack.installed(folder);
        long done = ShaderPack.done(folder);
        if (pack != null) {
            note(tr("Shader pack: ", "着色器包：") + ShaderPack.describe(pack) + tr("; ", "；") + Math.min(done, pack.shaders)
                    + tr(" prepared so far. New ones are added as you play.", " 个已预先编译。游玩时会加入新的着色器。"));
        } else {
            note(tr("No shader pack yet. Each shader the game uses is kept in it as you play, and prepared ahead from the "
                            + "next start, so places and effects stutter only the first time.",
                    "尚无着色器包。游戏用到的每个着色器都会在游玩时存入包中，下次启动起预先编译，场景和特效只在首次出现时卡顿。"));
        }
        flag(tr("Keep new shaders in the pack", "将新着色器加入包"),
                tr("Adds each shader the game uses for the first time. Applies at once.",
                        "将游戏首次使用的着色器加入包中。立即生效。"),
                "no_shader_record", true);
        exclusive(tr("Shader preparation", "着色器预编译"),
                tr("Translates the packs' shaders ahead, so they're ready when the game first asks (translations only: no "
                        + "GPU memory, and the cache keeps only an index in RAM). Background: one thread on the slow cores, "
                        + "from a minute after the start, only with 1.5 GB free. Fast: from the title screen, 2-4 threads, "
                        + "while there's 1 GB free (it pauses below that); the overlay's SHADERS line shows PREP done/total. "
                        + "Off pauses it. From the next start (Off: at once).",
                        "预先翻译包内着色器，游戏首次需要时即可直接使用（仅翻译：不占 GPU 显存，缓存在内存中只保留索引）。后台：启动约一分钟后，用一个小核线程，仅在可用内存 1.5 GB 以上时进行。"
                                + "快速：从标题画面开始，2-4 个线程，可用内存 1 GB 以上时进行（低于则暂停）；悬浮信息的 SHADERS 行显示 PREP 进度。关闭即暂停。下次启动生效（关闭立即生效）。"),
                new String[] {tr("Background", "后台"), tr("Fast (before playing)", "快速（游玩前）"), tr("Off", "关闭")},
                new String[] {null, "shader_warmup_fast", "no_shader_warmup"});
        action(tr("Import shaders (.pack or .zip)", "导入着色器（.pack 或 .zip）"),
                tr("A p3r_shaders.pack (or a zip with it) is merged into the one here. A zip exported from this menu also "
                        + "brings its caches (translated shaders and pipeline lists), which replace these. From the next start.",
                        "将 p3r_shaders.pack（或包含它的 zip）合并到现有包中。从此菜单导出的 zip 还会带上缓存（已翻译的着色器和管线列表），并替换现有缓存。下次启动生效。"),
                () -> {
                    dialog.dismiss();
                    activity.importShaders();
                });
        action(tr("Export shaders (.zip)", "导出着色器（.zip）"),
                tr("The pack, the translated shaders (spirv.bin) and the pipeline lists as one zip, to keep or to give to "
                        + "another phone. Not the driver's own cache, which only works on this one.",
                        "将着色器包、已翻译的着色器（spirv.bin）和管线列表打包为一个 zip，可备份或分享给其他手机。不包括仅适用于本机的驱动缓存。"),
                () -> {
                    dialog.dismiss();
                    activity.exportShaders();
                });
        if (pack != null)
            action(tr("Remove the shader pack", "移除着色器包"),
                    tr("Deletes p3r_shaders.pack. What it built stays in the SPIR-V cache.", "删除 p3r_shaders.pack。已编译的内容仍保留在 SPIR-V 缓存中。"),
                    () -> {
                        ShaderPack.remove(folder);
                        build();
                    });
        buildGameSpeed();
    }

    // Turbo: the game itself runs faster (runtime nnsdk/game_speed.cpp), not the port
    private void buildGameSpeed() {
        header(tr("Turbo", "加速"));
        note(tr("The touch controls' Turbo button runs the game itself faster (battles, walking, animations, cutscenes) "
                        + "while it's held. Like any button, Touch controls → Edit layout moves it, hides it, changes its look "
                        + "or makes it tap to hold (a tap turns turbo on, the next off). Turbo is off when the game starts.",
                "触屏的加速按钮按住时让游戏本身加速（战斗、移动、动画、过场）。与其他按键一样，可在「触控 → 编辑布局」中移动、隐藏、修改外观，或设为点按锁定（点一次开启，再点一次关闭）。游戏启动时加速为关闭。"));
        final int[] speeds = {150, 200, 250, 300, 350, 400};
        final String[] names = {"x1.5", "x2", "x2.5", "x3", "x3.5", "x4"};
        choice(tr("Turbo speed", "加速倍数"),
                tr("How fast the game runs with turbo on. The frame rate goes up by as much if the phone can make it; "
                        + "if not, each frame moves the game further instead (full speed up to x3 at 30 fps). Very high "
                        + "speeds can make things timed to frames misbehave. Applies at once.",
                        "加速开启时的游戏速度。手机性能允许时帧率同比提高；否则每帧推进更多游戏时间（30 fps 下最多可达 x3 全速）。速度过高可能使按帧计时的内容出错。立即生效。"),
                names, () -> {
                    int t = GameActivity.turboPercent(ini);
                    for (int i = 0; i < speeds.length; i++)
                        if (speeds[i] == t) return i;
                    return 1;
                }, v -> ini.set("turbo_speed", speeds[v] == 200 ? null : Integer.toString(speeds[v])));
        int[] keys = turboHotkey();
        action(tr("Turbo controller hotkey: ", "加速手柄快捷键：") + hotkeyName(keys),
                tr("Buttons pressed together on the controller turn turbo on and off; that press doesn't reach the game. "
                        + "None until you set one.", "在手柄上同时按下这些按键即可开关加速，这次按下不会传给游戏。默认未设置。"),
                this::captureHotkey);
        if (keys.length > 0)
            action(tr("Clear the turbo hotkey", "清除加速快捷键"), tr("No controller hotkey for turbo.", "取消加速的手柄快捷键。"),
                    () -> {
                        ini.set(TURBO_HOTKEY, null);
                        build();
                    });
    }

    static final String TURBO_HOTKEY = "turbo_hotkey";  // mhs3.ini: Android key codes joined by "+" (runtime android_main.cpp)

    private int[] turboHotkey() {
        String v = ini.get(TURBO_HOTKEY);
        if (v == null) return new int[0];
        java.util.List<Integer> keys = new java.util.ArrayList<>();
        for (String part : v.split("\\+")) {
            try {
                int k = Integer.parseInt(part.trim());
                if (k > 0) keys.add(k);
            } catch (NumberFormatException ignored) {
            }
        }
        int[] out = new int[keys.size()];
        for (int i = 0; i < out.length; i++) out[i] = keys.get(i);
        return out;
    }

    private String hotkeyName(int[] keys) {
        if (keys.length == 0) return tr("none", "无");
        StringBuilder b = new StringBuilder();
        for (int k : keys) b.append(b.length() > 0 ? " + " : "").append(Controls.keyName(k));
        return b.toString();
    }

    // Waits for one to three controller buttons held together; the chord is taken when they're all let go
    private void captureHotkey() {
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(tr("Turbo hotkey", "加速快捷键"), 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));
        TextView ask = text(tr("Hold up to three controller buttons together, then let go.", "在手柄上同时按住最多三个按键，然后松开。"),
                16, CREAM, false);
        ask.setPadding(0, dp(12), 0, dp(4));
        box.addView(ask);
        TextView now = text(tr("Now: ", "当前：") + hotkeyName(turboHotkey()), 14, DIM, false);
        box.addView(now);

        final java.util.List<Integer> chord = new java.util.ArrayList<>();
        final java.util.Set<Integer> down = new java.util.HashSet<>();
        final boolean[] done = {false};
        d.setOnKeyListener((dialog, keyCode, ev) -> {
            boolean pad = (ev.getSource() & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK
                    | InputDevice.SOURCE_DPAD)) != 0 && ev.getDevice() != null && !ev.getDevice().isVirtual();
            if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) return false;
            if (!pad) return keyCode != KeyEvent.KEYCODE_BACK;
            if (ev.getAction() == KeyEvent.ACTION_DOWN && ev.getRepeatCount() == 0) {
                down.add(keyCode);
                if (!chord.contains(keyCode) && chord.size() < 3) chord.add(keyCode);
                int[] keys = new int[chord.size()];
                for (int i = 0; i < keys.length; i++) keys[i] = chord.get(i);
                now.setText(hotkeyName(keys));
            } else if (ev.getAction() == KeyEvent.ACTION_UP) {
                down.remove(keyCode);
                if (down.isEmpty() && !chord.isEmpty() && !done[0]) {
                    done[0] = true;
                    StringBuilder v = new StringBuilder();
                    for (int k : chord) v.append(v.length() > 0 ? "+" : "").append(k);
                    ini.set(TURBO_HOTKEY, v.toString());
                    d.dismiss();
                    changed();
                    build();
                }
            }
            return true;
        });
        TextView cancel = text(tr("Cancel", "取消"), 16, GOLD, false);
        cancel.setPadding(0, dp(14), 0, 0);
        cancel.setOnClickListener(v -> d.dismiss());
        box.addView(cancel);
        d.setContentView(box);
        Window w = d.getWindow();
        if (w != null) w.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(0));
        d.show();
        box.requestFocus();
    }

    // ---- ReShade (ReShadeFiles; runtime nvn/reshade) ------------------------------------------------------------------

    static String reshadeMessage;  // what the last import said (the menu comes back with it)

    private void buildReShade() {
        header("ReShade");
        if (folder == null) {
            note(tr("Pick the game folder first.", "请先选择游戏目录。"));
            return;
        }
        if (reshadeMessage != null) {
            note(reshadeMessage);
            reshadeMessage = null;
        }
        final java.util.List<String> presets = ReShadeFiles.presetNames(folder);
        final java.util.List<String> packs = ReShadeFiles.packs(folder);
        appToggle(tr("ReShade", "ReShade"),
                tr("Runs a ReShade preset's effects (.fx) over the picture, before the picture filter, on frame generation's "
                        + "frames too. Import the preset's shader packs (.zip, as they come) and the preset (.ini) below. "
                        + "No depth buffer here: effects that need it (ambient occlusion, depth of field) do nothing or look "
                        + "wrong. Heavy effects cost a lot of GPU on a phone. Applies at once (the first frame after a change "
                        + "compiles the effects: a short pause).",
                        "在画面上运行 ReShade 预设的效果（.fx），在画面滤镜之前，补帧画面同样生效。请在下方导入预设所需的着色器包（原样的 .zip）和预设（.ini）。"
                        + "此处没有深度缓冲：需要深度的效果（环境光遮蔽、景深）无效或显示异常。重型效果在手机上很耗 GPU。立即生效（更改后的第一帧会编译效果，短暂停顿）。"),
                () -> ini.on("reshade"), v -> ini.set("reshade", v ? "1" : null));
        if (!presets.isEmpty()) {
            final String[] names = presets.toArray(new String[0]);
            choice(tr("Preset", "预设"), tr("Which preset runs.", "运行哪个预设。"), names, () -> {
                int i = presets.indexOf(ini.get("reshade_preset"));
                return Math.max(i, 0);
            }, v -> ini.set("reshade_preset", names[v]));
        }
        String status = ReShadeFiles.status(folder);
        note(tr("Shader packs: ", "着色器包：") + (packs.isEmpty() ? tr("none", "无") : String.join(", ", packs))
                + (status != null && ini.on("reshade") ? "\n" + tr("Last run: ", "上次运行：") + status : ""));
        action(tr("Add a shader pack (.zip)", "添加着色器包（.zip）"),
                tr("A ReShade shader pack as a .zip, kept as it is (its .fx, .fxh and textures). A single preset at the "
                        + "zip's root is added and chosen too.", "ReShade 着色器包 .zip，按原样保存（.fx、.fxh 与贴图）。若 zip 根目录只有一个预设，也会一并添加并选用。"),
                () -> {
                    dialog.dismiss();
                    activity.importReShadePack();
                });
        action(tr("Add a preset (.ini)", "添加预设（.ini）"),
                tr("A ReShade preset: which effects run, in which order, with which values. Its effects come from the "
                        + "shader packs, found by name.", "ReShade 预设：运行哪些效果、顺序和参数。效果按名称从着色器包中查找。"),
                () -> {
                    dialog.dismiss();
                    activity.importReShadePreset();
                });
        if (!packs.isEmpty()) {
            final String[] names = packs.toArray(new String[0]);
            action(tr("Remove a shader pack", "移除着色器包"), tr("Deletes a pack from the library.", "从库中删除一个着色器包。"),
                    () -> dropDown(tr("Remove a shader pack", "移除着色器包"), names, -1, i -> {
                        ReShadeFiles.deletePack(folder, names[i]);
                        build();
                    }));
        }
        if (!presets.isEmpty()) {
            final String[] names = presets.toArray(new String[0]);
            action(tr("Remove a preset", "移除预设"), tr("Deletes a preset.", "删除一个预设。"),
                    () -> dropDown(tr("Remove a preset", "移除预设"), names, -1, i -> {
                        ReShadeFiles.deletePreset(folder, names[i]);
                        if (names[i].equals(ini.get("reshade_preset"))) ini.set("reshade_preset", null);
                        build();
                    }));
        }
    }

    // ---- Mods & cheats (ModFiles; runtime fs.cpp's mod layer and cheats.cpp; as the MH Rise port's) --------------------

    static String modMessage;  // what the last import said (the menu comes back with it)
    private static final String MY_CHEATS = "My cheats";  // the mod the editor writes new cheats into

    private void buildMods() {
        if (folder == null) {
            note(tr("Pick the game folder first.", "请先选择游戏目录。"));
            return;
        }
        if (modMessage != null) {
            note(modMessage);
            modMessage = null;
        }
        header(tr("Mods", "MOD"));
        if (activity.restartPending)
            action(tr("Restart to apply your changes", "重启以应用更改"),
                    tr("Mods with game files were added, removed, or turned on or off: those load when the game starts.",
                            "已添加、移除或启停含游戏资源的 MOD，这些资源在游戏启动时加载。"), activity::restartGame);
        note(tr("Switch mods (romfs/) and PC .arc mods: a PC mod's archives are made into the Switch's when it's added "
                        + "(textures, materials, sounds). Game files load on the next start.",
                "支持 Switch MOD（romfs/）和 PC .arc MOD：添加 PC MOD 时会把其 .arc 转换为 Switch 格式（贴图、材质、音效）。游戏文件在下次启动时加载。"));
        action(tr("Add a mod (.zip, .rar or .7z)", "添加 MOD（.zip、.rar 或 .7z）"),
                tr("A zip, rar or 7z with Unreal mod files (.pak, .utoc, .ucas: put in ~mods), an xrd777/ or romfs/ folder, or cheats/. Restart to apply its game files.",
                        "含 Unreal 模组文件（.pak、.utoc、.ucas，放入 ~mods）、xrd777/ 或 romfs/ 目录、或 cheats/ 的 ZIP、RAR 或 7Z。游戏文件需重启生效。"),
                () -> {
                    dialog.dismiss();
                    activity.importMod();
                });
        List<ModFiles.Mod> mods = ModFiles.list(folder);
        for (ModFiles.Mod m : mods) {
            java.util.List<String> contents = new java.util.ArrayList<>();
            if (m.romfs) contents.add(tr("Game files", "游戏文件"));
            if (m.cheats) contents.add(tr("Cheats", "金手指"));
            String what = contents.isEmpty() ? tr("No supported files", "没有支持的文件") : android.text.TextUtils.join(", ", contents);
            toggle(m.name, what + tr(". In ", "。目录：") + m.dir.getName() + ".", () -> m.on ? 1 : 0, v -> {
                if (!ModFiles.setOn(m, v != 0)) {
                    android.widget.Toast.makeText(activity, tr("Couldn't rename ", "无法重命名 ") + m.dir.getName(),
                            android.widget.Toast.LENGTH_LONG).show();
                } else if (m.romfs) {
                    activity.restartPending = true;
                }
                build();
            });
        }
        if (!mods.isEmpty()) {
            String[] names = new String[mods.size()];
            for (int i = 0; i < names.length; i++) names[i] = mods.get(i).name;
            action(tr("Remove a mod", "移除 MOD"), tr("Deletes the mod's folder and everything in it.", "删除该 MOD 的目录及其中所有文件。"),
                    () -> dropDown(tr("Remove a mod", "移除 MOD"), names, -1,
                            i -> dropDown(tr("Delete ", "删除 ") + names[i] + "?", new String[] {tr("Keep it", "保留"), tr("Delete it", "删除")}, -1, k -> {
                                if (k == 1) {
                                    boolean game = mods.get(i).romfs && mods.get(i).on;
                                    if (ModFiles.delete(mods.get(i)) && game) activity.restartPending = true;
                                }
                                build();
                            })));
        }

        header(tr("Cheats", "金手指"));
        String buildId = ModFiles.buildId(folder);
        note(buildId != null
                ? tr("Atmosphere cheats for build ", "Atmosphère 金手指，构建 ID ") + buildId + tr(". They apply at once.", "。立即生效。")
                : tr("Can't read the game's build ID, so no cheats can be listed.", "无法读取游戏构建 ID，因此无法列出金手指。"));
        if (buildId == null) return;
        action(tr("Add a cheat file (.txt)", "添加金手指文件（.txt）"),
                tr("Pick a cheat .txt for this version of the game (Atmosphere / Eden format). It goes into a mod of its own, "
                        + "named after the file. A file named after another build ID is for another game version and isn't taken.",
                        "选择与当前游戏版本匹配的金手指文本（Atmosphère / Eden 格式），将以文件名创建独立 MOD。其他构建 ID 的文件不会被导入。"),
                () -> {
                    dialog.dismiss();
                    activity.importCheats();
                });
        action(tr("Write a cheat", "编写金手指"),
                tr("A new cheat: its name, then its codes (8-digit hex words, as in any Atmosphere cheat file). It goes into "
                        + "the mod \"" + MY_CHEATS + "\" and is listed below to turn on.",
                        "新建金手指：先输入名称，再输入代码（8 位十六进制，与 Atmosphère 金手指文件相同）。保存到 MOD「" + MY_CHEATS + "」，并在下方列出以便开启。"),
                this::writeCheat);
        boolean any = false;
        for (ModFiles.Mod m : mods) {
            if (!m.on) continue;
            List<File> files = ModFiles.cheatFiles(m, buildId);
            for (File f : files) {
                List<ModFiles.Cheat> cheats = ModFiles.cheats(m, f);
                note("◆ " + m.name + (files.size() > 1 ? " · " + f.getName() : ""));
                for (ModFiles.Cheat c : cheats) {
                    if (c.master) continue;
                    any = true;
                    toggle(c.name, tr("From ", "来源：") + m.name + tr(". On: it runs 12 times a second, as on the console.",
                            "。开启后每秒执行 12 次，与主机一致。"), () -> ini.on(c.key) ? 1 : 0, v -> ini.setOn(c.key, v != 0));
                }
                action(tr("Edit ", "编辑 ") + m.name + tr("'s cheat file", " 的金手指文件"),
                        tr("The whole file as text: rename, fix or delete cheats, or paste more in. Saved as you close the box; "
                                + "applies within a second.", "以文本编辑整个文件：重命名、修改、删除或粘贴金手指。关闭对话框时保存，约一秒内生效。"),
                        () -> editCheatFile(f));
            }
            int other = ModFiles.otherBuilds(m, buildId);
            if (other > 0) note(m.name + ": " + other + tr(" cheat file(s) for another game version, not used.", " 个其他游戏版本的金手指文件已跳过。"));
        }
        if (!any) note(tr("No cheats yet. Add a cheat file, write one, or add a mod with a cheats folder.",
                "尚无金手指。可添加金手指文件、自行编写，或添加包含 cheats 目录的 MOD。"));
    }

    // The editor: a name, then the codes, appended to My cheats' file for this build
    private void writeCheat() {
        File file = ModFiles.cheatFile(folder, MY_CHEATS);
        if (file == null) return;
        dialog.dismiss();
        new TextPrompt(activity, chinese).show(tr("Cheat name", "金手指名称"), tr("As it shows in the list", "在列表中显示的名称"), "", "",
                1, 64, false, false, name -> {
                    if (name == null || name.trim().isEmpty()) {
                        reopen();
                        return;
                    }
                    askCheatCodes(file, name.trim().replace("]", ")"), "", "");
                });
    }

    private void askCheatCodes(File file, String name, String typed, String error) {
        new TextPrompt(activity, chinese).show(tr("Codes for ", "代码：") + name,
                tr("8-digit hex words, a line per opcode (e.g. 04000000 00123456 0098967F)", "每行一条指令，8 位十六进制（例：04000000 00123456 0098967F）"),
                typed, error, 1, 8192, false, true, codes -> {
                    if (codes == null) {
                        reopen();
                        return;
                    }
                    StringBuilder clean = new StringBuilder();
                    for (String line : codes.split("\\r?\\n")) {
                        String l = line.trim().toUpperCase(java.util.Locale.ROOT);
                        if (l.isEmpty()) continue;
                        if (!l.matches("[0-9A-F]{8}( +[0-9A-F]{8})*")) {
                            askCheatCodes(file, name, codes, tr("Not a code line: ", "不是有效的代码行：") + line.trim());
                            return;
                        }
                        clean.append(l.replaceAll(" +", " ")).append('\n');
                    }
                    if (clean.length() == 0) {
                        askCheatCodes(file, name, codes, tr("No codes.", "没有代码。"));
                        return;
                    }
                    try {
                        java.nio.file.Files.createDirectories(file.getParentFile().toPath());
                        String before = file.isFile() ? new String(java.nio.file.Files.readAllBytes(file.toPath()),
                                java.nio.charset.StandardCharsets.UTF_8) : "";
                        String text = before + (before.isEmpty() || before.endsWith("\n") ? "" : "\n") + (before.isEmpty() ? "" : "\n")
                                + "[" + name + "]\n" + clean;
                        java.nio.file.Files.write(file.toPath(), text.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                        ini.setOn(ModFiles.key(MY_CHEATS, name), true);
                        modMessage = tr("Cheat \"", "金手指「") + name + tr("\" saved and turned on.", "」已保存并开启。");
                    } catch (java.io.IOException e) {
                        modMessage = tr("Couldn't save it: ", "保存失败：") + e.getMessage();
                    }
                    reopen();
                });
    }

    private void editCheatFile(File f) {
        String text;
        try {
            text = new String(java.nio.file.Files.readAllBytes(f.toPath()), java.nio.charset.StandardCharsets.UTF_8);
        } catch (java.io.IOException e) {
            modMessage = tr("Couldn't read it: ", "无法读取：") + e.getMessage();
            build();
            return;
        }
        dialog.dismiss();
        new TextPrompt(activity, chinese).show(f.getParentFile().getParentFile().getName(), tr("[name] lines start a cheat, {name} the master code",
                "[名称] 开始一个金手指，{名称} 为主代码"), text, "", 0, 1 << 20, false, true, edited -> {
                    if (edited != null && !edited.equals(text)) {
                        try {
                            java.nio.file.Files.write(f.toPath(), edited.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                            modMessage = tr("Cheat file saved.", "金手指文件已保存。");
                        } catch (java.io.IOException e) {
                            modMessage = tr("Couldn't save it: ", "保存失败：") + e.getMessage();
                        }
                    }
                    reopen();
                });
    }

    // The menu again, rebuilt (a cheat added or a file changed)
    private void reopen() {
        build();
        show();
    }

    // ---- Debug → Shaders and Driver workarounds: for one GPU or driver's bugs (as the MH Rise port's) --------------------
    private void buildWorkarounds() {
        if (gpu == null) gpu = GpuInfo.read(folder);
        header(tr("Shaders", "着色器"));
        flag(tr("Texture arrays (bindless)", "纹理数组（无绑定）"),
                tr("How shaders read many of the game's textures at once. Turn it off if your driver draws things black. "
                        + "Shaders are translated again with the change; takes effect on the next start.",
                        "控制着色器一次读取多张纹理的方式。若驱动导致物体显示为黑色可关闭。更改后着色器会重新翻译，下次启动生效。"),
                "sin_bindless_arrays", true);
        flag(tr("Integer vertex attributes", "整数顶点属性"),
                tr("Integer vertex data (bone indices…) reaches the shader as integers, as on the console. Off: as floats, "
                        + "for a driver that draws characters wrong with it. Applies to new pipelines.",
                        "将骨骼索引等整数顶点数据以整数传给着色器（与主机相同）。关闭：以浮点传入，用于开启后角色显示异常的驱动。对新管线生效。"),
                "sin_entradas_enteras", true);
        flag(tr("Optimise compute shaders", "优化计算着色器"),
                tr("Runs the game's compute shaders through spirv-opt before the driver sees them (Qualcomm's driver "
                        + "miscompiles some without it: the hunter's face skinning).", "在交给驱动前用 spirv-opt 优化游戏的计算着色器（高通驱动不优化时会编译错部分着色器）。") + tr(" Shaders are translated again; takes effect on the next start.", " 着色器会重新翻译，下次启动生效。"),
                "sin_spirv_opt", true);
        if (gpu.adreno()) {
            header(tr("Driver workarounds", "驱动兼容选项"));
            flag(tr("Qualcomm: return after a switch", "高通：switch 后返回"),
                    tr("A return on a switch's impossible path instead of \"unreachable\", which Qualcomm's driver mishandles.",
                            "switch 不可达的分支使用 return 代替「unreachable」，高通驱动处理后者有误。") + tr(" Shaders are translated again; takes effect on the next start.", " 着色器会重新翻译，下次启动生效。"),
                    "sin_return_qualcomm", true);
            flag(tr("Qualcomm: emulated shuffle", "高通：模拟 shuffle"),
                    tr("Shuffles with a dynamic index are emulated, as in Eden.", "模拟动态索引的 shuffle 操作，与 Eden 相同。") + tr(" Shaders are translated again; takes effect on the next start.", " 着色器会重新翻译，下次启动生效。"),
                    "sin_shuffle_qualcomm", true);
            note(tr("Render pass shortcuts: for flicker that only shows with tiled rendering. Turn on one at a time to "
                    + "find which one it is. Each costs a little speed. Applies at once.", "用于排查分块渲染时的闪烁。可逐项开启检查，每项都会增加少许开销。立即生效。"));
            flag(tr("No clears in the pass", "独立执行清除"),
                    tr("A clear the game asks for is done on its own, not folded into the start of the next render pass.",
                            "游戏请求清除时单独执行，不并入下一次渲染通道的开头。"),
                    "sin_clear_diferido", false);
            flag(tr("Save every image", "保存所有图像"),
                    tr("Everything a render pass draws is written back, even what the port thinks isn't read again.",
                            "将每次渲染的结果写回，即使预计不会再次读取也保存。"),
                    "sin_store_ops", false);
            flag(tr("Full render area", "使用完整渲染区域"),
                    tr("Each render pass covers the whole image, not just the part that's drawn.", "每个渲染通道覆盖整张图像。"),
                    "sin_area", false);
        }
        if (gpu.mali()) {
            if (!gpu.adreno()) header(tr("Driver workarounds", "驱动兼容选项"));
            flag(tr("Mali: return after a switch", "Mali：switch 后返回"),
                    tr("The same fix for ARM's driver and PanVK.", "在 ARM 和 PanVK 驱动上使用相同的返回处理。") + tr(" Shaders are translated again; takes effect on the next start.", " 着色器会重新翻译，下次启动生效。"),
                    "no_return_mali", true);
            flag(tr("Mali: subgroup workaround", "Mali：子组兼容"),
                    tr("On GPUs whose subgroups are smaller than the Switch's 32 (Mali: 16), translate shaders without subgroup "
                            + "operations, as the MH Rise port needs. It is slower, so off unless the game needs it. "
                            + "Shaders are translated again; takes effect on the next start.",
                            "在子组小于 Switch 的 32 的 GPU 上（Mali 为 16），翻译着色器时不使用子组操作（MH Rise 移植版需要）。会更慢，因此默认关闭。着色器会重新翻译，下次启动生效。"),
                    "mali_subgroups", false);
            flag(tr("Mali: quad swaps for derivatives", "Mali：导数用四元组交换"),
                    tr("Even without subgroups, the game's screen-space derivatives use quad swaps (cheap and exact). Off: "
                            + "emulated, for a driver that gets them wrong.", "即使不使用子组，游戏的屏幕空间导数仍使用四元组交换（开销低且精确）。关闭：模拟实现，用于处理有误的驱动。") + tr(" Shaders are translated again; takes effect on the next start.", " 着色器会重新翻译，下次启动生效。"),
                    "no_quad_derivatives", true);
        }
        if (!gpu.adreno() && !gpu.mali()) header(tr("Driver workarounds", "驱动兼容选项"));
        flag(tr("Guarded buffer reads", "保护缓冲区读取"),
                tr("Reads past the end of a buffer give 0, as on the Switch, instead of whatever memory is there (Mali can "
                        + "fault on those and drop a frame's work). Costs some speed; off unless something goes black. Takes "
                        + "effect on the next start.",
                        "越过缓冲区末尾的读取返回 0（与 Switch 相同），而不是读取任意内存（Mali 可能因此出错并丢弃一帧的工作）。会降低一些性能；除非出现黑屏，否则保持关闭。下次启动生效。"),
                "robusto", false);
    }

    private void buildDebug() {
        header(tr("Debug", "调试"));
        flag(tr("Verbose log", "详细日志"),
                tr("log.txt line by line (read it while the game runs, and nothing is lost if it crashes) with more "
                        + "detail and a stack dump every 15 s. Slower: for bug reports. Takes effect on the next start.",
                        "逐行写入 log.txt（游戏运行时可读取，崩溃时不丢失），信息更详细，并每 15 秒转储一次调用栈。会变慢，用于错误报告。下次启动生效。"),
                "registro", false);
        exclusive(tr("Controller face buttons", "手柄面键布局"),
                tr("How A, B, X and Y are read. Automatic: by position on most controllers (Android's way), and on a "
                        + "Retroid as its Xbox / Retro mode says. Change it if A and B come out swapped.",
                        "A、B、X、Y 的读取方式。自动：多数手柄按位置读取（Android 的方式），Retroid 按其 Xbox / Retro 模式读取。若 A、B 颠倒可更改。"),
                new String[] {tr("Automatic", "自动"), tr("By position (Xbox)", "按位置（Xbox）"), tr("By name (Nintendo)", "按名称（任天堂）")},
                new String[] {null, "botones_xbox", "botones_retro"});
        flag(tr("GPU breadcrumbs", "GPU 执行标记"),
                tr("Marks before and after each pass on the GPU, so when the driver drops the work (black screen, a GPU "
                        + "hang) log.txt says which pass it stopped in. Not part of the verbose log. Slower. Takes effect "
                        + "on the next start.", "在 GPU 上每个渲染阶段前后写入标记，驱动丢弃任务（黑屏、GPU 卡死）时 log.txt 会显示停在哪个阶段。不包含在详细日志中。会变慢。下次启动生效。"),
                "migas", false);
        action(tr("Profile one GPU frame", "分析一帧 GPU 耗时"),
                tr("Writes how long each pass of the next frame takes on the GPU to log.txt (\"perfil GPU\" lines). Use it "
                        + "where the game is slow.", "将下一帧各渲染阶段的 GPU 耗时写入 log.txt（「perfil GPU」行）。请在游戏较慢的位置使用。"),
                () -> {
                    reportStatus = BugReport.trigger(folder, "perfil_gpu", "")
                            ? tr("GPU profile requested: it's in log.txt in a moment.", "已请求 GPU 分析，稍后写入 log.txt。")
                            : tr("Couldn't write the request.", "无法写入请求。");
                    dialog.dismiss();
                });
        flag(tr("Performance stats", "性能统计"),
                tr("Every 10 seconds, where the port's CPU and GPU time goes (\"perfil\" and \"[os] threads\" lines in the "
                        + "log), without the rest of the detailed log. Turn it on, play a minute where it's slow, and send "
                        + "the report.", "每 10 秒将 CPU 与 GPU 耗时分布写入日志（「perfil」与「[os] threads」行），不含其他详细日志。开启后在较慢的位置游玩一分钟再保存报告即可。"),
                "perf_stats", false);
        header(tr("Bug report", "问题报告"));
        note(tr("Stand where the problem shows, tap Capture this frame, wait a few seconds, then Save the bug report and "
                + "send the zip from your Download folder.", "在能看到问题的位置点「捕获当前帧」，稍等几秒，再保存错误报告。压缩包位于下载目录。"));
        action(tr("Capture this frame", "捕获当前帧"),
                tr("Saves the next frame's pictures (every render target, depth and shadow maps) and a trace of its draws "
                        + "to the log. The game stutters for a moment. Old captures are cleared first.",
                        "保存下一帧的渲染目标、深度、阴影纹理及绘制记录。捕获时会短暂停顿，并先清理旧捕获。"),
                () -> {
                    BugReport.capture(folder);
                    reportStatus = tr("Frame captured. Wait a few seconds before saving the report.", "已请求捕获，请稍等几秒再保存报告。");
                    dialog.dismiss();
                });
        toggle(tr("Capture button", "悬浮捕获按钮"),
                tr("A small round button over the game, so a frame can be captured right where the problem shows without "
                        + "opening this menu. Tap it to capture, hold it to save the report, drag it out of the way.",
                        "轻点悬浮按钮可捕获当前帧，长按可保存报告，拖动可调整位置。"),
                () -> Ini.fileOn(folder, CaptureButton.SWITCH) ? 1 : 0, v -> {
                    Ini.setFile(folder, CaptureButton.SWITCH, v != 0);
                    activity.showCapture();
                });
        action(tr("Save bug report", "保存错误报告"),
                tr("Puts log.txt, the last session's log and the settings in Download/mhs3-report.zip, to attach to an "
                        + "issue on GitHub.", "将 log.txt、上次会话的日志和设置保存到 Download/mhs3-report.zip，可附加到 GitHub issue。"),
                this::saveReport);
        if (reportStatus != null) note(reportStatus);
        buildWorkarounds();  // Shaders and Driver workarounds, after the bug report (as the MH Rise port's)
    }

    private void buildTouch() {
        header(tr("Touch controls", "触控"));
        toggle(tr("On-screen controls", "显示虚拟手柄"),
                tr("The buttons, sticks and the gear over the game. Off, they are all hidden: Back opens the settings.", "在游戏画面上显示按键、摇杆和齿轮按钮。关闭后全部隐藏，可用返回键打开设置。"),
                () -> cfg.touchOn ? 1 : 0, v -> cfg.touchOn = v != 0);
        number(tr("Opacity", "不透明度"), tr("How much of the game shows through the controls.", "调整透过控件看到游戏画面的程度。"), 20, 100, 5, " %", () -> cfg.opacity, v -> cfg.opacity = v);
        number(tr("Size", "大小"), tr("All controls at once. Each one also has its own, in Edit layout.", "统一调整所有控件大小。可在「编辑布局」中单独调整各个控件。"), 60, 160, 5, " %", () -> cfg.size,
                v -> cfg.size = v);
        choice(tr("Touch vibration", "触控振动"), tr("A short tap of the phone when an on-screen control is pressed. (The controller's is under Controller.)", "按下屏幕控件时手机的短暂振动。（手柄振动在「实体手柄」中设置。）"),
                new String[] {tr("Off", "关"), tr("Light", "弱"), tr("Medium", "中"), tr("Strong", "强")},
                () -> cfg.vibration, v -> {
                    cfg.vibration = v;
                    activity.tick();
                });
        toggle(tr("Slide between buttons", "滑动切换按键"),
                tr("A finger moving from one button to another lets go of the first and presses the second, without lifting.", "手指从一个按键滑到另一个时，松开前一个并按下后一个，无需抬手。"),
                () -> cfg.slide ? 1 : 0, v -> cfg.slide = v != 0);
        toggle(tr("Camera swipe", "滑动转动视角"),
                tr("Dragging a finger on the game, away from the controls, turns the camera, as in a phone game. A tap still "
                        + "goes to the game's touch screen. If you'd rather use the right stick, show it below and turn "
                        + "this off.", "在控件以外的区域拖动可转动镜头；轻点仍传给游戏触屏。也可以在布局中显示右摇杆并关闭此项。"),
                () -> cfg.cameraSwipe ? 1 : 0, v -> {
                    cfg.cameraSwipe = v != 0;
                    build();  // (the camera warning at the end of the page)
                });
        number(tr("Swipe speed", "滑动速度"), tr("How far the camera turns for the same drag.", "相同拖动距离对应的镜头转动幅度。"), 25, 300, 25, " %", () -> cfg.swipeSpeed,
                v -> cfg.swipeSpeed = v);
        number(tr("Stick dead zone", "摇杆死区"),
                tr("How far a touch stick moves from its centre before it counts.", "虚拟摇杆离开中心多远后开始响应。"), 0, 30, 1, " %",
                () -> cfg.touchDeadzone, v -> cfg.touchDeadzone = v);
        toggle(tr("Tap a stick: L3 / R3", "轻点摇杆触发 L3 / R3"),
                tr("A short tap on a stick, without moving it, presses it (L3 left, R3 right). Their own buttons are there too.", "轻点未移动的左、右摇杆可分别触发 L3、R3，也可使用独立按键。"),
                () -> cfg.stickPress ? 1 : 0, v -> cfg.stickPress = v != 0);
        action(tr("Edit layout", "编辑布局"),
                tr("Drag each control where you want it. At the top: its size, hide or show it, and back to the original.", "拖动控件以调整位置。顶部可更改大小、隐藏或显示控件，以及恢复默认布局。"),
                () -> {
                    dialog.dismiss();
                    activity.startEditing();
                });
        action(tr("Export layout", "导出布局"), tr("Saves the whole touch layout to a file: where each control is, its look and pictures, "
                + "and the added buttons. To keep it, or give it to someone.", "将所有控件的位置、外观、图片，以及添加的按键保存到文件。"), () -> {
                    dialog.dismiss();
                    activity.exportLayout();
                });
        action(tr("Import layout", "导入布局"), tr("Replaces the touch layout with one from an exported file (from this phone or another: "
                + "places follow the screen).", "用导出的文件替换当前触控布局。可从其他设备导入，位置会按屏幕比例调整。"), () -> {
                    dialog.dismiss();
                    activity.importLayout();
                });
        action(tr("Reset layout", "重置布局"),
                tr("The traditional layout, every control in its place and at its size.", "将所有控件恢复到默认位置与大小。"),
                () -> {
                    cfg.resetLayout();
                    changed();
                    build();
                });

        // (showing and hiding each control is in Edit layout: Hide / Show on the chosen one)
        if (!cfg.shown[Controls.Ctl.RSTICK.ordinal()] && !cfg.cameraSwipe)
            note(tr("The right stick is hidden and camera swipe is off: nothing on the screen turns the camera. Show the stick "
                    + "in Edit layout, or turn camera swipe on.", "右摇杆已隐藏，滑动视角也已关闭。若要用触屏转动镜头，请在编辑布局中显示右摇杆，或开启滑动视角。"));
    }

    private void buildController() {
        header(tr("Controller", "实体手柄"));
        number(tr("Dead zone", "死区"), tr("How far a controller stick moves before it counts (both sticks).", "实体手柄左右摇杆离开中心多远后开始响应。"), 0, 40, 1, " %",
                () -> cfg.padDeadzone, v -> cfg.padDeadzone = v);
        number(tr("Analog triggers", "模拟扳机"),
                tr("How far an analog trigger travels before it presses ZL / ZR.", "实体扳机按下多少行程后触发 ZL / ZR。"), 10, 90, 5, " %",
                () -> cfg.trigger, v -> cfg.trigger = v);
        choice(tr("Right stick", "右摇杆"),
                tr("Which axes the right stick is read from. By controller: Z/RZ on Android and Xbox pads, RX/RY (with the "
                        + "triggers on Z/RZ) on many generic ones. Change it if the camera won't move or moves on its own.", "选择读取右摇杆的轴。自动模式下，Android 和 Xbox 手柄使用 Z/RZ，部分通用手柄使用 RX/RY。镜头不动或自行移动时可调整。"),
                new String[] {tr("By controller", "按手柄识别"), "Z / RZ", "RX / RY"}, () -> cfg.rightAxes,
                v -> cfg.rightAxes = v);

        toggle(tr("Hide touch controls when a controller is connected", "连接手柄时隐藏触控按键"),
                tr("The on-screen buttons and sticks go away while a controller is connected and come back when it's unplugged. "
                        + "Touch the screen to bring them back meanwhile. The gear stays.",
                        "连接手柄时隐藏屏幕按键和摇杆，拔出后恢复。期间触摸屏幕可临时显示。齿轮按钮保留。"),
                () -> cfg.hideOnPad ? 1 : 0, v -> cfg.hideOnPad = v != 0);
        String padName = GameActivity.controllerConnected();
        note(padName != null ? tr("Connected now: ", "当前已连接：") + padName
                             : tr("No controller is connected right now.", "当前未连接手柄。"));

        header(tr("Haptic feedback", "手柄震动"));
        number(tr("Strength", "强度"), tr("How strongly the controller vibrates, as a share of the game's own vibration: 100 is as the game "
                + "asks, 0 turns it off. Raise it if your controller's motors feel weak.", "手柄震动相对于游戏原始震动的强度：100 为游戏原值，0 为关闭。若手柄马达偏弱可调高。"),
                0, 200, 10, " %", () -> cfg.rumble, v -> cfg.rumble = v);
        toggle(tr("Vibrate the phone", "手机震动"), tr("When no controller with a motor is connected, play the game's vibration on the phone itself.", "未连接带马达的手柄时，用手机自身播放游戏的震动。"),
                () -> cfg.rumblePhone ? 1 : 0, v -> cfg.rumblePhone = v == 1);
        action(tr("Test vibration", "测试震动"), tr("A short pulse on the connected controller at this strength.", "以当前强度让已连接的手柄短暂震动一下。"), () -> {
            if (!activity.rumbleTest())
                android.widget.Toast.makeText(activity, tr("No controller with a vibration motor found.", "未找到带震动马达的手柄。"),
                        android.widget.Toast.LENGTH_SHORT).show();
        });
        note(tr("Needs a controller Android can vibrate: wired and many Bluetooth ones, and on Android 12 and up the Xbox and "
                + "PlayStation pads with both motors. The phone's own vibration for the touch controls is under Touch controls.",
                "需要 Android 能驱动震动的手柄：有线手柄、多数蓝牙手柄；Android 12 及以上还支持 Xbox / PlayStation 双马达手柄。触控时手机自身的振动在「触控」中设置。"));

        header(tr("Button mapping", "按键映射"));
        note(tr("Tap a Switch button, then press the controller button you want for it. Everything else keeps its usual "
                + "place. To swap two buttons, map each one to the other.", "点按一个 Switch 按键，再按要绑定的实体手柄按键。要交换两个键，需分别映射。"));
        for (int i = 0; i < Controls.BUTTONS.length; i++) {
            final int b = i;
            String value = cfg.mapKey[i] == 0 ? tr("Default", "默认") : Controls.keyName(cfg.mapKey[i]);
            row(mapNames[i], value, tr("The controller button that presses ", "选择用于触发游戏中 ") + mapNames[i] + tr(" in the game.", "的实体按键。"),
                    v -> captureKey(b), false);
        }
        row(tr("Reset mapping", "重置映射"), "", tr("Every controller button back to its usual place.", "恢复所有实体手柄按键的默认映射。"), v -> {
            Arrays.fill(cfg.mapKey, 0);
            changed();
            build();
        }, false);

        header(tr("Custom bindings", "自定义绑定"));
        note(tr("A controller key (or two controller buttons held together) that presses one or several console buttons at "
                + "once. These are the controller's own: they don't show on the screen and have nothing to do with the touch "
                + "controls or their layout.", "用手柄的某个键（或同时按住两个手柄键）一次按下一个或多个 Switch 按键。这些仅属于手柄，不会显示在屏幕上，与触控及其布局无关。"));
        boolean any = false;
        for (int i = 0; i < Controls.BINDS; i++) {
            if (cfg.bindButtons[i] == 0) continue;
            any = true;
            final int k = i;
            row(cfg.bindName(k), bindValue(k), tr("Change the buttons it presses, or the controller key or buttons that fire it.", "更改要按下的按键，或触发它的手柄按键。"),
                    v -> editBinding(k), false);
        }
        if (!any) note(tr("None yet.", "暂无。"));
        action(tr("+ Add button / combo", "+ 添加按键 / 组合键"), tr("A new binding: pick the console buttons to press, then the controller key that does it.", "新建绑定：先选要按下的 Switch 按键，再选触发它的手柄按键。"), () -> {
            int j = cfg.freeBind();
            if (j < 0)
                android.widget.Toast.makeText(activity, tr("All the slots are used: delete one first.", "槽位已满，请先删除一个。"),
                        android.widget.Toast.LENGTH_SHORT).show();
            else editBinding(j);
        });
    }

    // What fires a custom binding, for its row in the list
    private String bindValue(int k) {
        StringBuilder sb = new StringBuilder();
        if (cfg.bindKey[k] != 0) sb.append(tr("key: ", "键位：")).append(Controls.keyName(cfg.bindKey[k]));
        if (cfg.bindPad[k] != 0) {
            if (sb.length() > 0) sb.append("  ·  ");
            sb.append(tr("pad: ", "手柄：")).append(Controls.names(cfg.bindPad[k]));
        }
        return sb.length() == 0 ? tr("not fired by anything yet", "尚未设置触发键") : sb.toString();
    }

    private String[] mappingNames() {
        return new String[] {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", tr("+ (Plus)", "+（加号）"), tr("− (Minus)", "−（减号）"),
        tr("L3 (left stick press)", "L3（按下左摇杆）"), tr("R3 (right stick press)", "R3（按下右摇杆）"), tr("D-pad up", "方向键上"), tr("D-pad down", "方向键下"), tr("D-pad left", "方向键左"), tr("D-pad right", "方向键右"),
        tr("Left stick up", "左摇杆向上"), tr("Left stick down", "左摇杆向下"), tr("Left stick left", "左摇杆向左"), tr("Left stick right", "左摇杆向右"), tr("Right stick up", "右摇杆向上"), tr("Right stick down", "右摇杆向下"),
        tr("Right stick left", "右摇杆向左"), tr("Right stick right", "右摇杆向右")};
    }

    // ---- button mapping -------------------------------------------------------------------------------------------------

    // Waits for one controller button (or an analog trigger, or a hat direction) and maps it to Controls.BUTTONS[b]
    private void captureKey(int b) {
        captureKey(mapNames[b], cfg.mapKey[b], key -> {
            for (int i = 0; i < cfg.mapKey.length; i++)
                if (cfg.mapKey[i] == key) cfg.mapKey[i] = 0;  // (one controller button, one Switch button)
            cfg.mapKey[b] = key;
        });
    }

    // The same for anything a key is mapped to: set gets the key pressed, or 0 for Default (none)
    private void captureKey(String what, int current, IntConsumer set) {
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(tr("Map ", "映射 ") + what, 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));
        TextView ask = text(tr("Press the controller button or keyboard key for ", "请按下要绑定到以下功能的实体手柄或键盘按键：") + what + ".", 16, CREAM, false);
        ask.setPadding(0, dp(12), 0, dp(4));
        box.addView(ask);
        box.addView(text(current == 0 ? tr("Now: none of its own", "当前未绑定") : tr("Now: ", "当前：") + Controls.keyName(current), 14, DIM, false));

        final boolean[] done = {false};
        final IntConsumer take = key -> {
            if (done[0]) return;
            done[0] = true;
            set.accept(key);
            d.dismiss();
            changed();
            build();
        };
        d.setOnKeyListener((dialog, keyCode, ev) -> {
            // (a controller's, or a physical keyboard's: not the on-screen one's)
            boolean pad = (ev.getSource() & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK
                    | InputDevice.SOURCE_DPAD | InputDevice.SOURCE_KEYBOARD)) != 0 && ev.getDevice() != null
                    && !ev.getDevice().isVirtual();
            if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) return false;
            if (!pad) return keyCode != KeyEvent.KEYCODE_BACK;  // (the back gesture still closes it)
            if (ev.getAction() == KeyEvent.ACTION_UP && ev.getRepeatCount() == 0) take.accept(keyCode);
            return true;  // (on release, so the press doesn't also reach the menu)
        });
        // Analog triggers and hats send motion, not keys: they're mapped as the keys they stand for
        box.setFocusable(true);
        box.setFocusableInTouchMode(true);
        box.setOnGenericMotionListener((v, ev) -> {
            if ((ev.getSource() & InputDevice.SOURCE_JOYSTICK) == 0) return false;
            float lt = Math.max(ev.getAxisValue(MotionEvent.AXIS_LTRIGGER), ev.getAxisValue(MotionEvent.AXIS_BRAKE));
            float rt = Math.max(ev.getAxisValue(MotionEvent.AXIS_RTRIGGER), ev.getAxisValue(MotionEvent.AXIS_GAS));
            float hx = ev.getAxisValue(MotionEvent.AXIS_HAT_X), hy = ev.getAxisValue(MotionEvent.AXIS_HAT_Y);
            if (lt > 0.6f) take.accept(KeyEvent.KEYCODE_BUTTON_L2);
            else if (rt > 0.6f) take.accept(KeyEvent.KEYCODE_BUTTON_R2);
            else if (hy < -0.5f) take.accept(KeyEvent.KEYCODE_DPAD_UP);
            else if (hy > 0.5f) take.accept(KeyEvent.KEYCODE_DPAD_DOWN);
            else if (hx < -0.5f) take.accept(KeyEvent.KEYCODE_DPAD_LEFT);
            else if (hx > 0.5f) take.accept(KeyEvent.KEYCODE_DPAD_RIGHT);
            return true;
        });

        LinearLayout buttons = new LinearLayout(activity);
        buttons.setPadding(0, dp(14), 0, 0);
        TextView usual = button(tr("Default", "默认"), false);
        usual.setOnClickListener(v -> {
            done[0] = true;
            set.accept(0);
            d.dismiss();
            changed();
            build();
        });
        TextView cancel = button(tr("Cancel", "取消"), true);
        cancel.setOnClickListener(v -> {
            done[0] = true;
            d.dismiss();
        });
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0, dp(46), 1);
        half.setMargins(dp(4), 0, dp(4), 0);
        buttons.addView(usual, half);
        buttons.addView(cancel, new LinearLayout.LayoutParams(half));
        box.addView(buttons);

        d.setContentView(box);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            DisplayMetrics m = activity.getResources().getDisplayMetrics();
            w.setLayout(Math.min(dp(520), (int) (m.widthPixels * 0.7f)), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        d.show();
        box.requestFocus();
    }

    // ---- the layout editor's Edit: one control -------------------------------------------------------------------------

    // Its size and opacity (sliders), its colour, edge and a picture; the shape too but for the d-pad's (a stick's is
    // its base's), an icon and a label for a button or the menu; and for a button tap to hold, and a combo's buttons
    // or a copy of a console button as a new one (a combo of that button alone, so a controller button can fire it too)
    void editControl(Controls.Ctl c) {
        final int k = c.ordinal();
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(cfg.name(c), 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));

        final TextView sizeValue = text("", 16, GOLD, false);
        Runnable showSize = () -> sizeValue.setText(Math.round(cfg.place[k][2] * 100) + " %");
        showSize.run();
        box.addView(rowView(tr("Size", "大小"), sizeValue, tr("This control's size, on top of the size of all of them (Touch controls).", "在全局触控大小基础上调整此控件的大小。")));
        SeekBar size = new SeekBar(activity);
        size.setMax(200);  // (50 % to 250 %)
        size.setProgress(Math.round(cfg.place[k][2] * 100) - 50);
        size.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int value, boolean user) {
                if (!user) return;
                cfg.place[k][2] = (value + 50) / 100f;
                showSize.run();
                changed();
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        size.setPadding(dp(16), dp(10), dp(16), dp(10));
        goldBar(size);
        box.addView(size);

        final TextView alphaValue = text("", 16, GOLD, false);
        Runnable showAlpha = () -> alphaValue.setText(cfg.alpha[k] + " %");
        showAlpha.run();
        box.addView(rowView(tr("Opacity", "不透明度"), alphaValue, tr("This control's opacity, as a share of the opacity of all of them.", "相对于全局不透明度调整此控件的不透明度。")));
        SeekBar alpha = new SeekBar(activity);
        alpha.setMax(90);  // (10 % to 100 %)
        alpha.setProgress(cfg.alpha[k] - 10);
        alpha.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int value, boolean user) {
                if (!user) return;
                cfg.alpha[k] = value + 10;
                showAlpha.run();
                changed();
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        alpha.setPadding(dp(16), dp(10), dp(16), dp(10));
        goldBar(alpha);
        box.addView(alpha);

        final boolean button = Controls.isButton(c), stick = Controls.isStick(c),
                menu = c == Controls.Ctl.MENU || c == Controls.Ctl.MOD || c == Controls.Ctl.TURBO;
        if (c != Controls.Ctl.DPAD)
            box.addView(pickRow(tr("Shape", "形状"), chinese ? new String[]{"默认", "圆形", "圆角方形", "方形"} : Controls.SHAPES, () -> cfg.shape[k], v -> cfg.shape[k] = v,
                    stick ? tr("The stick's base. Its own: the usual circle.", "摇杆底座的形状。默认使用圆形。")
                          : tr("Its own: the usual look (a combo of one button looks like that button).", "默认使用原有外观，单键组合与对应的按键外观一致。")));
        if (button || menu)
            box.addView(pickRow(tr("Icon", "图标"), chinese ? new String[]{"无（文字）", "上箭头", "下箭头", "左箭头", "右箭头", "星形", "菱形", "盾牌", "刀刃", "准星", "短横线"} : Controls.ICONS, () -> cfg.icon[k], v -> cfg.icon[k] = v,
                    menu ? (c == Controls.Ctl.MOD ? tr("An icon instead of MOD.", "用图标替换 MOD 文字。") : c == Controls.Ctl.TURBO ? tr("An icon instead of ▶▶ and the speed.", "用图标替换 ▶▶ 和速度。") : tr("An icon instead of the gear.", "用图标替换齿轮。")) : tr("An icon instead of the button's letters.", "用图标替换按键文字。")));
        final TextView edgeValue = text("", 16, GOLD, false);
        Runnable showEdge = () -> edgeValue.setText(cfg.outline[k] == 0 ? tr("None", "无") : cfg.outline[k] + " %");
        showEdge.run();
        box.addView(rowView(tr("Outline", "描边"), edgeValue, tr("The width of its bronze edge (0: none).", "铜色边框宽度，0 表示无边框。")));
        SeekBar edge = new SeekBar(activity);
        edge.setMax(300);
        edge.setProgress(cfg.outline[k]);
        edge.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int value, boolean user) {
                if (!user) return;
                cfg.outline[k] = value;
                showEdge.run();
                changed();
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        edge.setPadding(dp(16), dp(10), dp(16), dp(10));
        goldBar(edge);
        box.addView(edge);
        box.addView(pickRow(tr("Colour", "颜色"), chinese ? new String[]{"酒红（游戏默认）", "黑色", "深红", "藏蓝", "墨绿", "紫色", "灰蓝", "透明"} : Controls.COLORS, () -> cfg.color[k], v -> cfg.color[k] = v,
                stick ? tr("The stick's base and knob. Clear: only the edges, the game showing through.", "摇杆底座与摇杆帽的颜色。透明时仅显示轮廓。")
                      : tr("Its plate. Clear: only its edge, the game showing through.", "按键底色。透明时仅显示轮廓。")));
        final TextView labelValue = text("", 16, GOLD, false);
        Runnable showLabel = () -> labelValue.setText(cfg.label[k] == null ? tr("Its own", "默认") : cfg.label[k]);
        showLabel.run();
        LinearLayout labelRow = rowView(tr("Label", "标签"), labelValue, tr("Your own text on it instead of ", "输入自定义文字以替换") + (menu ? tr("the gear", "齿轮图标") : tr("its letters", "按键文字"))
                + tr(" (empty: its own).", "（留空使用默认值）。"));
        labelRow.setOnClickListener(v -> new TextPrompt(activity, chinese).show(tr("Label", "标签"), tr("Empty for its own", "留空使用默认值"),
                cfg.label[k] == null ? "" : cfg.label[k], "", 0, 12, false, false, text -> {
                    if (text == null) return;
                    cfg.label[k] = text.trim().isEmpty() ? null : text.trim();
                    showLabel.run();
                    changed();
                }));
        if (button || menu) box.addView(labelRow);
        final TextView imageValue = text(cfg.image[k] ? tr("Yours  ▾", "自定义  ▾") : tr("None  ▾", "无  ▾"), 16, GOLD, false);
        LinearLayout imageRow = rowView(tr("Picture", "图像"), imageValue,
                (stick ? tr("An image of yours as the stick's knob (it moves with your thumb)", "使用自选图片作为随手指移动的摇杆帽")
                       : tr("An image of yours instead of its drawing", "使用自选图片替换控件图案"))
                        + tr(", kept with the layout (and in exported layouts). Pressed, it darkens.", "，图片随布局保存和导出。按下时图片会变暗。"));
        imageRow.setOnClickListener(v -> dropDown(tr("Picture", "图像"), cfg.image[k] ? new String[] {tr("Choose another…", "更换图片…"), tr("Remove", "移除")}
                                                                            : new String[] {tr("Choose an image…", "选择图片…")}, -1, i -> {
            if (i == 1) {
                cfg.clearImage(c);
                imageValue.setText(tr("None  ▾", "无  ▾"));
                changed();
                return;
            }
            d.dismiss();
            activity.pickImage(c, () -> editControl(c));  // (the dialog again, with the picture)
        }));
        box.addView(imageRow);
        box.addView(pickRow(tr("Picture shape", "图片形状"), new String[] {stick ? tr("Cut round", "裁成圆形") : tr("Cut to the button", "裁成按键形状"), tr("The picture's own", "原图比例")},
                () -> cfg.fit[k] ? 1 : 0, v -> cfg.fit[k] = v != 0,
                stick ? tr("Cut round: the picture fills the knob, with its edge. The picture's own: only the picture, "
                        + "in its proportions (the stick still takes touches on its whole base).", "裁成圆形会填满摇杆帽并保留边框。原图比例仅显示图片，整个底座仍可触控。")
                      : tr("Cut to the control: the picture fills its shape, with its edge. The picture's own: only the "
                        + "picture, in its proportions, and only where it's drawn takes touches (a see-through "
                        + "background doesn't).", "裁成按键形状会填满控件并保留边框。按原图比例显示时，只有非透明部分响应触控。")));
        if (button || c == Controls.Ctl.TURBO) {
            box.addView(pickRow(tr("Tap to hold", "点按锁定"), new String[] {tr("Off", "关"), tr("On", "开")}, () -> cfg.hold[k] ? 1 : 0, v -> cfg.hold[k] = v != 0,
                    tr("On: a tap presses it and keeps it pressed until the next tap (a small diamond shows it).", "点按一次保持按下，再点一次松开。小菱形表示已锁定。")));
            if (c.combo()) {
                LinearLayout r = rowView(tr("Buttons it presses", "要按下的按键"), text("›", 16, GOLD, false),
                        tr("What a touch of it presses. (A controller button for it: Settings → Controller → Custom bindings.)", "设置触摸它时同时按下的按键。（手柄按键请在「设置 → 实体手柄 → 自定义绑定」中设置。）"));
                r.setOnClickListener(v -> {
                    d.dismiss();
                    editCombo(c.comboIndex());
                });
                box.addView(r);
            } else if (c != Controls.Ctl.TURBO) {
                LinearLayout r = rowView(tr("Copy as a new button", "复制为新按键"), text("›", 16, GOLD, false),
                        tr("Adds another ", "添加一个新的 ") + Controls.label(c) + tr(" button, for the touch screen only.", "按键，仅用于触屏。"));
                r.setOnClickListener(v -> {
                    int j = cfg.freeCombo();
                    if (j < 0) return;
                    Controls.Ctl copy = Controls.Ctl.values()[Controls.Ctl.COMBO1.ordinal() + j];
                    cfg.combo[j] = cfg.buttons(c);
                    float[] p = cfg.place[copy.ordinal()];
                    p[0] = Math.min(0.95f, cfg.place[k][0] + 0.06f);
                    p[1] = cfg.place[k][1];
                    p[2] = cfg.place[k][2];
                    cfg.shown[copy.ordinal()] = true;
                    cfg.shape[copy.ordinal()] = cfg.shape[k];
                    cfg.icon[copy.ordinal()] = cfg.icon[k];
                    cfg.hold[copy.ordinal()] = cfg.hold[k];
                    cfg.color[copy.ordinal()] = cfg.color[k];
                    cfg.alpha[copy.ordinal()] = cfg.alpha[k];
                    cfg.label[copy.ordinal()] = cfg.label[k];
                    cfg.outline[copy.ordinal()] = cfg.outline[k];
                    d.dismiss();
                    changed();
                });
                box.addView(r);
            }
        }

        TextView ok = button(tr("Done", "完成"), true);
        ok.setOnClickListener(v -> d.dismiss());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(46));
        lp.setMargins(dp(4), dp(10), dp(4), 0);
        box.addView(ok, lp);
        ScrollView sv = new ScrollView(activity);
        sv.addView(box);
        d.setContentView(sv);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            DisplayMetrics m = activity.getResources().getDisplayMetrics();
            w.setLayout(Math.min(dp(560), (int) (m.widthPixels * 0.8f)), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        d.show();
    }

    private void goldBar(SeekBar bar) {
        bar.setProgressTintList(ColorStateList.valueOf(GOLD));
        bar.setProgressBackgroundTintList(ColorStateList.valueOf(EDGE));
        bar.setThumbTintList(ColorStateList.valueOf(GOLD));
    }

    // A row in a dialog: its value, and a tap opens the drop-down (two options: flips)
    private LinearLayout pickRow(String title, String[] options, IntSupplier get, IntConsumer set, String help) {
        final TextView value = text("", 16, GOLD, false);
        final boolean many = options.length > 2;
        Runnable show = () -> value.setText(options[get.getAsInt()] + (many ? "  ▾" : ""));
        show.run();
        LinearLayout r = rowView(title, value, help);
        r.setOnClickListener(v -> {
            if (!many) {
                set.accept(1 - get.getAsInt());
                show.run();
                changed();
                return;
            }
            dropDown(title, options, get.getAsInt(), i -> {
                set.accept(i);
                show.run();
                changed();
            });
        });
        return r;
    }

    // ---- combo editor (an added touch button) and binding editor (the controller's) -----------------------------------

    // The console buttons in rows of eight: tap one to add it to mask or take it away
    private LinearLayout buttonChips(final long[] mask) {
        LinearLayout grid = new LinearLayout(activity);
        grid.setOrientation(LinearLayout.VERTICAL);
        LinearLayout line = null;
        final TextView[] chips = new TextView[Controls.BUTTONS.length];
        for (int i = 0; i < Controls.BUTTONS.length; i++) {
            if (i % 8 == 0) {
                line = new LinearLayout(activity);
                grid.addView(line);
            }
            final int b = i;
            TextView chip = text(Controls.NAMES[i], 16, CREAM, true);
            chip.setGravity(Gravity.CENTER);
            chip.setOnClickListener(v -> {
                mask[0] ^= Controls.BUTTONS[b];
                paintChip(chips[b], (mask[0] & Controls.BUTTONS[b]) != 0);
            });
            chips[i] = chip;
            paintChip(chip, (mask[0] & Controls.BUTTONS[i]) != 0);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(44), 1);
            lp.setMargins(dp(3), dp(3), dp(3), dp(3));
            line.addView(chip, lp);
        }
        return grid;
    }

    private void showDialog(Dialog d, LinearLayout box) {
        d.setContentView(box);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            DisplayMetrics m = activity.getResources().getDisplayMetrics();
            w.setLayout(Math.min(dp(620), (int) (m.widthPixels * 0.85f)), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        d.show();
    }

    // An added touch button's buttons. Touch only: its controller button is a custom binding (Settings → Controller).
    void editCombo(int k) {
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(cfg.comboName(k), 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));
        box.addView(text(tr("The buttons it presses:", "同时按下的按键"), 14, DIM, false));
        final long[] mask = {cfg.combo[k]};
        box.addView(buttonChips(mask));
        box.addView(text(tr("For the touch screen only. A controller button that does this is a custom binding: Settings → Controller.",
                "仅用于触屏。若要用手柄按键触发，请在「设置 → 实体手柄 → 自定义绑定」中添加。"), 13, DIM, false));

        LinearLayout buttons = new LinearLayout(activity);
        buttons.setPadding(0, dp(10), 0, 0);
        TextView clear = button(tr("Clear", "清除"), false);
        clear.setOnClickListener(v -> {
            cfg.combo[k] = 0;
            d.dismiss();
            changed();
            build();
        });
        TextView ok = button(tr("Save", "保存"), true);
        ok.setOnClickListener(v -> {
            cfg.combo[k] = mask[0];
            d.dismiss();
            changed();
            build();
        });
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0, dp(46), 1);
        half.setMargins(dp(4), 0, dp(4), 0);
        buttons.addView(clear, half);
        buttons.addView(ok, new LinearLayout.LayoutParams(half));
        box.addView(buttons);
        showDialog(d, box);
    }

    // A custom binding of the controller (Settings → Controller): the console buttons it presses, and what fires it: a
    // controller or keyboard key, and/or a pair of controller buttons held together. Nothing is written until Save.
    void editBinding(int k) {
        final boolean existing = cfg.bindButtons[k] != 0;
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(existing ? cfg.bindName(k) : tr("New binding", "新建绑定"), 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));
        box.addView(text(tr("The buttons it presses:", "同时按下的按键"), 14, DIM, false));
        final long[] mask = {cfg.bindButtons[k]};
        final long[] pad = {cfg.bindPad[k]};
        final int[] key = {cfg.bindKey[k]};
        box.addView(buttonChips(mask));

        // a controller or keyboard key of any kind (pressed to pick it)
        final TextView keyValue = text("", 16, GOLD, false);
        LinearLayout keyRow = rowView(tr("Controller key", "手柄按键"), keyValue,
                tr("Any key of a controller or keyboard: tap, then press it.", "手柄或键盘的任意键：点选后按下该键。"));
        final Runnable showKey = () -> keyValue.setText((key[0] == 0 ? tr("None", "无") : Controls.keyName(key[0])) + "  ›");
        showKey.run();
        keyRow.setOnClickListener(v -> captureKey(tr("this binding", "此绑定"), key[0], picked -> {
            key[0] = picked;
            showKey.run();
        }));
        box.addView(keyRow);

        // or a button (or two together) of the controller, from a drop-down
        final TextView padValue = text("", 16, GOLD, false);
        LinearLayout padRow = rowView(tr("Controller buttons", "手柄组合键"), padValue,
                tr("One button, or two held together (L3 + R3, ZL + ZR…).", "单个按键，或同时按住两个（L3 + R3、ZL + ZR 等）。"));
        final Runnable showPad = () -> padValue.setText((pad[0] == 0 ? tr("None", "无") : Controls.names(pad[0])) + "  ▾");
        showPad.run();
        padRow.setOnClickListener(v -> {
            int at = 0;
            final String[] names = new String[Controls.PAD_TRIGGERS.length];
            for (int i = 0; i < names.length; i++) {
                if (Controls.PAD_TRIGGERS[i] == pad[0]) at = i;
                names[i] = Controls.PAD_TRIGGERS[i] == 0 ? tr("None", "无") : Controls.names(Controls.PAD_TRIGGERS[i]);
            }
            dropDown(tr("Controller buttons", "手柄组合键"), names, at, i -> {
                pad[0] = Controls.PAD_TRIGGERS[i];
                showPad.run();
            });
        });
        box.addView(padRow);

        LinearLayout buttons = new LinearLayout(activity);
        buttons.setPadding(0, dp(10), 0, 0);
        TextView remove = button(existing ? tr("Delete", "删除") : tr("Cancel", "取消"), false);
        remove.setOnClickListener(v -> {
            if (existing) cfg.removeBind(k);
            d.dismiss();
            changed();
            build();
        });
        TextView ok = button(tr("Save", "保存"), true);
        ok.setOnClickListener(v -> {
            if (mask[0] == 0 || (key[0] == 0 && pad[0] == 0)) {
                android.widget.Toast.makeText(activity, mask[0] == 0
                        ? tr("Pick at least one button to press.", "请至少选择一个要按下的按键。")
                        : tr("Pick a controller key or buttons that fire it.", "请选择触发它的手柄按键。"), android.widget.Toast.LENGTH_SHORT).show();
                return;
            }
            if (key[0] != 0)
                for (int j = 0; j < Controls.BINDS; j++)
                    if (j != k && cfg.bindKey[j] == key[0]) cfg.bindKey[j] = 0;  // (one key, one of them)
            cfg.bindButtons[k] = mask[0];
            cfg.bindPad[k] = pad[0];
            cfg.bindKey[k] = key[0];
            d.dismiss();
            changed();
            build();
        });
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0, dp(46), 1);
        half.setMargins(dp(4), 0, dp(4), 0);
        buttons.addView(remove, half);
        buttons.addView(ok, new LinearLayout.LayoutParams(half));
        box.addView(buttons);
        showDialog(d, box);
    }

    private void paintChip(TextView chip, boolean on) {
        chip.setTextColor(on ? 0xFF281010 : CREAM);
        chip.setBackground(plate(on ? GOLD : ROW, 1, 4));
    }

    // ---- rows -----------------------------------------------------------------------------------------------------------

    private void header(String title) {
        TextView t = text(title, 18, GOLD, true);
        t.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        t.setPadding(dp(4), dp(16), 0, dp(4));
        list.addView(t);
        View line = rule(EDGE, 1);
        list.addView(line);
    }

    private void note(String s) {
        TextView t = text(s, 13, DIM, false);
        t.setPadding(dp(4), dp(6), dp(4), dp(2));
        list.addView(t);
    }

    // A row: title on the left, value and "?" on the right; a tap calls click(+1)
    private TextView row(String title, String value, String help, IntConsumer click, boolean steppers) {
        TextView v = text(value, 16, GOLD, false);
        LinearLayout r = rowView(title, v, help);
        r.setOnClickListener(x -> click.accept(1));
        list.addView(r);
        return v;
    }

    private LinearLayout rowView(String title, TextView value, String help) {
        LinearLayout outer = new LinearLayout(activity);
        outer.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams olp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        olp.setMargins(0, dp(4), 0, 0);
        outer.setLayoutParams(olp);
        outer.setBackground(plate(ROW, 1, 2));
        LinearLayout r = new LinearLayout(activity);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setPadding(dp(14), dp(10), dp(8), dp(10));
        TextView t = text(title, 16, CREAM, false);
        r.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        value.setPadding(dp(8), 0, dp(8), 0);
        r.addView(value);
        final TextView helpText = text(help, 13, DIM, false);
        helpText.setPadding(dp(14), 0, dp(14), dp(10));
        helpText.setVisibility(View.GONE);
        TextView q = text("?", 15, GOLD, true);
        q.setGravity(Gravity.CENTER);
        GradientDrawable ring = new GradientDrawable();
        ring.setShape(GradientDrawable.OVAL);
        ring.setStroke(dp(1), EDGE);
        q.setBackground(ring);
        q.setOnClickListener(x -> helpText.setVisibility(helpText.getVisibility() == View.GONE ? View.VISIBLE : View.GONE));
        r.addView(q, new LinearLayout.LayoutParams(dp(30), dp(30)));
        outer.addView(r);
        outer.addView(helpText);
        return outer;
    }

    private void toggle(String title, String help, IntSupplier get, IntConsumer set) {
        String[] onOff = {tr("Off", "关"), tr("On", "开")};
        choice(title, help, onOff, get, set);
    }

    // Two options (on / off): a tap flips it. More than two: a drop-down with the current one highlighted.
    private void choice(String title, String help, String[] options, IntSupplier get, IntConsumer set) {
        final TextView[] value = new TextView[1];
        final boolean list = options.length > 2;
        value[0] = row(title, options[get.getAsInt()] + (list ? "  ▾" : ""), help, step -> {
            if (!list) {
                set.accept((get.getAsInt() + step) % options.length);
                value[0].setText(options[get.getAsInt()]);
                changed();
                return;
            }
            dropDown(title, options, get.getAsInt(), i -> {
                set.accept(i);
                value[0].setText(options[get.getAsInt()] + "  ▾");
                changed();
            });
        }, false);
    }

    // The drop-down: a panel like the menu itself, with a title, the X and one row per option (current one in gold)
    private void dropDown(String title, String[] options, int current, IntConsumer pick) {
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackground(plate(PANEL, 2, 0));
        LinearLayout top = new LinearLayout(activity);
        top.setGravity(Gravity.CENTER_VERTICAL);
        top.setPadding(dp(16), dp(8), dp(8), dp(8));
        TextView t = text("◆  " + title, 18, GOLD, true);
        t.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        TextView close = text("✕", 20, CREAM, false);
        close.setPadding(dp(12), dp(2), dp(12), dp(2));
        close.setBackground(plate(0xFF1A0C09, 1, 2));
        close.setOnClickListener(v -> d.dismiss());
        top.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        top.addView(close);
        root.addView(top);
        root.addView(rule(RED, 2));
        root.addView(rule(GREEN, 1));
        LinearLayout items = new LinearLayout(activity);
        items.setOrientation(LinearLayout.VERTICAL);
        items.setPadding(dp(10), dp(6), dp(10), dp(10));
        for (int i = 0; i < options.length; i++) {
            final int k = i;
            final boolean on = i == current;
            LinearLayout r = new LinearLayout(activity);
            r.setGravity(Gravity.CENTER_VERTICAL);
            r.setPadding(dp(14), dp(12), dp(14), dp(12));
            r.setBackground(on ? gold() : plate(ROW, 1, 2));
            TextView name = text((on ? "◆  " : "") + options[i], 16, on ? 0xFF281010 : CREAM, on);
            r.addView(name, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            if (on) r.addView(text("◆", 14, 0xFF281010, true));
            r.setOnClickListener(v -> {
                d.dismiss();
                if (k != current) pick.accept(k);
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(4);
            items.addView(r, lp);
        }
        ScrollView sv = new ScrollView(activity);
        sv.addView(items);
        root.addView(sv);
        d.setContentView(root);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            DisplayMetrics m = activity.getResources().getDisplayMetrics();
            w.setLayout(Math.min(dp(460), (int) (m.widthPixels * 0.6f)), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        d.show();
    }

    // Selected drop-down row: gold with a glow, like the game's menus
    private GradientDrawable gold() {
        GradientDrawable g = new GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, new int[] {0xFFD4A43C, 0xFF8E5A22});
        g.setStroke(dp(2), 0xFFF0D080);
        g.setCornerRadius(dp(2));
        return g;
    }

    // Saved menu size, in %
    // Menu size on top of the screen's own: the menus were laid out on a phone about 400 dp tall, so a small phone
    // gets them a little smaller and a tablet bigger (the same share of the screen), then Menu size moves that
    static float screenFactor(android.content.Context c) {
        android.util.DisplayMetrics m = c.getResources().getDisplayMetrics();
        float shortDp = Math.min(m.widthPixels, m.heightPixels) / m.density;
        return Math.max(0.85f, Math.min(1.75f, shortDp / 400f));
    }

    static float sizeFactor(android.content.Context c) {
        return menuScale(c) / 100f * screenFactor(c);
    }

    static int menuScale(android.content.Context c) {
        try {
            return c.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE).getInt(SCALE_KEY, SCALE_DEFAULT);
        } catch (RuntimeException e) {
            return SCALE_DEFAULT;
        }
    }

    // A number with − and +: tapping the row also steps up (and wraps to the minimum past the maximum)
    private void number(String title, String help, int min, int max, int step, String unit, IntSupplier get, IntConsumer set) {
        TextView value = text(get.getAsInt() + unit, 16, GOLD, false);
        LinearLayout r = rowView(title, value, help);
        LinearLayout line = (LinearLayout) r.getChildAt(0);
        TextView minus = smallButton("−"), plus = smallButton("+");
        line.addView(minus, 1, new LinearLayout.LayoutParams(dp(40), dp(36)));
        line.addView(plus, 3, new LinearLayout.LayoutParams(dp(40), dp(36)));
        IntConsumer by = d -> {
            set.accept(Math.max(min, Math.min(max, get.getAsInt() + d)));
            value.setText(get.getAsInt() + unit);
            changed();
        };
        minus.setOnClickListener(x -> by.accept(-step));
        plus.setOnClickListener(x -> by.accept(step));
        r.setOnClickListener(x -> {
            int next = get.getAsInt() + step;
            set.accept(next > max ? min : next);
            value.setText(get.getAsInt() + unit);
            changed();
        });
        list.addView(r);
    }

    // ---- game switches --------------------------------------------------------------------------------------------------

    static File gameFolder(GameActivity a) {
        try {
            String path = new String(Files.readAllBytes(new File(a.getFilesDir(), "carpeta.txt").toPath())).trim();
            return path.isEmpty() ? null : new File(path);
        } catch (IOException e) {
            return null;
        }
    }

    // ---- bug report -------------------------------------------------------------------------------------------------

    private static String reportStatus;

    private void saveReport() {
        reportStatus = tr("Saving the report…", "正在保存报告…");
        build();
        BugReport.save(folder, chinese, done -> activity.runOnUiThread(() -> {
            reportStatus = done;
            build();
        }));
    }

    private boolean resetArmed;  // Restore default settings asks for a second tap

    // Every switch this menu writes, so Restore default settings also clears their old files (TV mode and the face buttons too;
    // the debug-only ones the runtime knows stay as they are).
    private static final String[] SWITCHES = {
        "60fps", "fps_20", "fps_25", "fps_40", "fps_45", "sin_fsr", "af_4x", "sin_af", "no_hud_frametime", "no_hud_cpu",
        "no_hud_gpu", "no_hud_ram", "no_hud_heat", "no_hud_shaders", "lsfg", "lsfg_flujo_50", "lsfg_flujo_100", "lsfg_media",
        "lsfg_guarda", "sin_sombras", "sin_sombras_dinamicas", "sombras_media", "sombras_baja", "texturas_media", "texturas_baja", "resolution_240", "resolution_360", "resolution_432", "resolution_480",
        "resolution_576", "resolution_648", "resolution_720", "sin_precalentado", "no_driver_cache", "sin_pipelines_async", "pipeline_threads_1", "pipeline_threads_2",
        "pipeline_threads_3", "pipeline_threads_6", "async_present", "gpu_unswizzle", "no_shader_record", "no_shader_warmup",
        "migas", "capture_button", "capture_button_on", "fg_builtin", "fg_target_60", "fg_target_90", "fg_target_120", "sombras_minima", "sombras_dos_cascadas", "sombras_una_cascada", "sombras_lejanas_alternas", "no_quad_derivatives", "no_return_mali", "sin_area", "sin_store_ops", "sin_clear_diferido", "sin_shuffle_qualcomm", "sin_return_qualcomm", "sin_spirv_opt", "sin_entradas_enteras", "short_subgroups", "no_robust", "perf_stats", "sin_prepase", "mali_subgroups", "robusto", "aspect_stretch", "hud_stretch", "hud_spread", "no_bc_astc", "bc_on_cpu", "sync_astc", "astc_cache_in_data_folder", "barreras_justas", "barrier_bits", "sin_aplazar_graficos", "no_adpf", "low_memory", "memory_saver", "memory_saver_balanced", "memory_saver_strong", "shader_warmup_fast", "sin_bindless_arrays",
        "sin_afinidad", "video_hw", "registro", "botones_xbox",
        "botones_retro", "sin_fps", TV_MODE, SYSTEM_BARS,
    };

    // A number from mhs3.ini within lo..hi (def when it isn't there or isn't a number)
    private int iniInt(String name, int lo, int hi, int def) {
        try {
            final String v = ini.get(name);
            if (v != null && !v.trim().isEmpty()) return Math.max(lo, Math.min(hi, Integer.parseInt(v.trim())));
        } catch (NumberFormatException ignored) {
        }
        return def;
    }

    private static int number(String v, int fallback) {
        try {
            return v == null ? fallback : Integer.parseInt(v.trim());
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    private boolean has(String name) {
        return name != null && ini.on(name);
    }

    private void put(String name, boolean on) {
        if (name != null) ini.setOn(name, on);
    }

    // An on / off row backed by a switch in mhs3.ini. inverted: the file turns it off (the sin_* ones).
    private void flag(String title, String help, String file, boolean inverted) {
        toggle(title, help, () -> has(file) != inverted ? 1 : 0, v -> put(file, (v != 0) != inverted));
    }

    // An on / off row of the app's own (mhs3.ini)
    private void appToggle(String title, String help, java.util.function.BooleanSupplier get,
                            java.util.function.Consumer<Boolean> set) {
        toggle(title, help, () -> get.getAsBoolean() ? 1 : 0, v -> set.accept(v != 0));
    }

    // A choice where each option (but the first, the default) is its own switch
    // Asks to restart the game now (a setting it takes as it starts), in the menu's own look
    private void askRestart() {
        final Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(14));
        box.setBackground(plate(PANEL, 2, 0));
        TextView title = text(tr("Restart the game?", "重启游戏？"), 20, GOLD, true);
        title.setTypeface(Typeface.create(Typeface.SERIF, Typeface.BOLD));
        box.addView(title);
        box.addView(rule(RED, 2));
        box.addView(rule(GREEN, 1));
        TextView message = text(tr("This applies when the game starts. Restart now? Unsaved progress is lost.",
                "此设置在游戏启动时生效。现在重启吗？未保存的进度会丢失。"), 15, CREAM, false);
        message.setPadding(0, dp(10), 0, dp(4));
        box.addView(message);
        LinearLayout buttons = new LinearLayout(activity);
        buttons.setPadding(0, dp(10), 0, 0);
        TextView later = button(tr("Later", "稍后"), false);
        later.setOnClickListener(v -> d.dismiss());
        TextView restart = button(tr("Restart", "重启"), true);
        restart.setOnClickListener(v -> {
            d.dismiss();
            dialog.dismiss();
            activity.restartGame();
        });
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0, dp(46), 1);
        half.setMargins(dp(4), 0, dp(4), 0);
        buttons.addView(later, half);
        buttons.addView(restart, new LinearLayout.LayoutParams(half));
        box.addView(buttons);
        showDialog(d, box);
        restart.requestFocus();
    }


    private void exclusive(String title, String help, String[] options, String[] files) {
        choice(title, help, options, () -> {
            for (int i = files.length - 1; i > 0; i--)
                if (has(files[i])) return i;
            return 0;
        }, v -> {
            for (int i = 1; i < files.length; i++) put(files[i], i == v);
        });
    }

    private void action(String title, String help, Runnable run) {
        row(title, "›", help, x -> run.run(), false);
    }

    // ---- pieces ---------------------------------------------------------------------------------------------------------

    private TextView smallButton(String s) {
        TextView b = text(s, 18, CREAM, true);
        b.setGravity(Gravity.CENTER);
        b.setBackground(plate(0xFF1A0C09, 1, 2));
        return b;
    }

    private TextView button(String s, boolean main) {
        TextView b = text(s, 16, main ? 0xFF281010 : CREAM, true);
        b.setGravity(Gravity.CENTER);
        b.setBackground(plate(main ? GOLD : 0xFF3E2616, 1, 4));
        return b;
    }

    private View rule(int color, int heightDp) {
        View v = new View(activity);
        v.setBackgroundColor(color);
        v.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(heightDp)));
        return v;
    }

    private GradientDrawable plate(int fill, int strokeDp, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setStroke(dp(strokeDp), EDGE);
        d.setCornerRadius(dp(radiusDp));
        return d;
    }

    private TextView text(String s, int sp, int color, boolean bold) {
        TextView t = new TextView(activity);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp * scale);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private int dp(int v) {  // (scaled by the menu size; 1 dp rules never vanish)
        float px = TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v * scale, activity.getResources().getDisplayMetrics());
        return v > 0 ? Math.max(1, Math.round(px)) : Math.round(px);
    }

    private static int parseInt(String v) {
        try {
            return Integer.parseInt(v.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }
}

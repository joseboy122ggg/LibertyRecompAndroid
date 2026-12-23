package com.libertyrecomp;

import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.res.AssetManager;
import android.os.Build;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * Hosts the Graine RexGlue runtime.
 *
 * <p>SDL owns the window, the event loop and the native thread. Before SDL
 * loads libmain.so this class only prepares what the runtime reads from the
 * environment:</p>
 * <ul>
 *   <li>{@code XDG_DATA_HOME} - the app's external files directory. The title
 *       keeps everything under {@code LibertyRecomp/} there, so the game is
 *       pushed to {@code /sdcard/Android/data/com.libertyrecomp/files/LibertyRecomp/game}
 *       without any storage permission.</li>
 *   <li>{@code REX_RESOURCES_DIR} - fonts, button prompts and the RPF key,
 *       copied out of the APK on the first launch of each install.</li>
 *   <li>{@code args.txt} next to {@code LibertyRecomp/} - one cvar per line,
 *       passed to SDL_main, so settings change without a rebuild.</li>
 *   <li>{@code driver.txt} beside it - "system" to bypass the bundled Turnip
 *       Vulkan driver.</li>
 * </ul>
 */
public class LibertyActivity extends SDLActivity {

    private static final String TAG = "LibertyRecomp";
    private static final String RESOURCES = "Resources";
    private static final String RESOURCES_STAMP = ".stamp";
    private static final String DEFAULT_ARGS = "default_args.txt";

    private String[] mArguments = new String[0];
    /** "--android_surface=WxH" in args.txt: fixed swapchain size, scaled to the panel by the display hardware. */
    private static final String SURFACE_ARGUMENT = "--android_surface=";
    private int mSurfaceWidth;
    private int mSurfaceHeight;
    private String mDriverMode = DriverBridge.TURNIP;
    /** driver.txt as found, for the launch report. */
    private String mDriverText;
    private File mDataRoot;
    private static final String LAUNCH_REPORT = "last_launch.txt";
    /** Intent extra from the launcher's "Play (Debug Log)". */
    static final String EXTRA_DEBUG_LOG = "debug_log";
    /** Launcher "Performance test settings": no sun shadow map. */
    static final String EXTRA_SHADOWS_OFF = "perf_shadows_off";
    /** Launcher "Performance test settings": fixed 0.5 draw distance. */
    static final String EXTRA_HALF_DRAW_DISTANCE = "perf_half_draw_distance";
    /** Launcher "Performance test settings": GPU held at its highest clock. */
    static final String EXTRA_GPU_TURBO = "perf_gpu_turbo";
    /** Launcher "Performance test settings": Android's sustained performance mode. */
    static final String EXTRA_SUSTAINED = "perf_sustained";
    /** Launcher "Performance test settings": draw distance follows thermal headroom. */
    static final String EXTRA_THERMAL_GUARD = "perf_thermal_guard";
    /** Launcher "Performance test settings": the port's shortcuts off (gta4_hack_registry.h). */
    static final String EXTRA_SAFE_MODE = "perf_safe_mode";
    /** Launcher "Performance test settings": reflection intervals in frames. */
    static final String EXTRA_WATER_REFLECTION_INTERVAL = "perf_water_reflection_interval";
    static final String EXTRA_OTHER_REFLECTION_INTERVAL = "perf_other_reflection_interval";
    /** Launcher "Optimization & Controls": graphics, resolution, population and touch overrides. */
    static final String EXTRA_OUTPUT_HEIGHT_CAP = "opt_output_height_cap";
    static final String EXTRA_UPSCALER = "opt_upscaler";
    static final String EXTRA_ANTI_ALIASING = "opt_anti_aliasing";
    static final String EXTRA_FRAME_LIMIT = "opt_frame_limit";
    static final String EXTRA_PRESENT_MODE = "opt_present_mode";
    static final String EXTRA_MOTION_BLUR = "opt_motion_blur";
    static final String EXTRA_SHADOW_MAP_SIZE = "opt_shadow_map_size";
    static final String EXTRA_REFLECTION_RESOLUTION = "opt_reflection_resolution";
    static final String EXTRA_TRAFFIC_DENSITY = "opt_traffic_density";
    static final String EXTRA_PARKED_CAR_DENSITY = "opt_parked_car_density";
    static final String EXTRA_PED_DENSITY = "opt_ped_density";
    static final String EXTRA_SKIP_INTRO = "opt_skip_intro";
    static final String EXTRA_TOUCH_CONTROLS = "opt_touch_controls";
    static final String EXTRA_TOUCH_LAYOUT = "opt_touch_layout";
    static final String EXTRA_TOUCH_SCALE = "opt_touch_scale";
    static final String EXTRA_TOUCH_OPACITY = "opt_touch_opacity";
    static final String EXTRA_TOUCH_EDIT_BUTTON = "opt_touch_edit_button";
    private boolean mDebugLog;
    private File mDebugLogFile;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        prepareEnvironment();
        super.onCreate(savedInstanceState);
        // A controller-driven game sends no touch events for minutes at a time.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // Steady clocks the device can hold, instead of peaks followed by
        // throttling (only where the device supports it).
        Intent intent = getIntent();
        if (intent != null && intent.getBooleanExtra(EXTRA_SUSTAINED, false)) {
            android.os.PowerManager power = (android.os.PowerManager) getSystemService(POWER_SERVICE);
            boolean supported = power != null && power.isSustainedPerformanceModeSupported();
            if (supported) getWindow().setSustainedPerformanceMode(true);
            android.util.Log.w("LibertyRecomp", "sustained performance mode: "
                    + (supported ? "on" : "not supported by this device"));
        }
    }

    /**
     * Picks the Vulkan driver before SDL loads libmain.so; see DriverBridge.
     * When no driver can run the game, the error thrown here is shown by
     * SDLActivity in a dialog instead of the game closing without a word.
     */
    @Override
    public void loadLibraries() {
        String status = DriverBridge.initialize(this, mDriverMode);
        String reason = DriverBridge.unusableReason(status);
        writeLaunchReport(status, reason);
        if (reason != null) {
            throw new UnsatisfiedLinkError(reason
                    + "\n\nSupported GPUs: Qualcomm Adreno 6xx and 7xx, ARM Mali (experimental)."
                    + "\nA report was saved to Android/data/" + getPackageName()
                    + "/files/" + LAUNCH_REPORT + ".");
        }
        super.loadLibraries();
    }

    /**
     * Device, GPU and driver facts of this launch in the data folder, so a
     * player without adb can attach them to a bug report.
     */
    @SuppressWarnings("deprecation")
    private void writeLaunchReport(String driverStatus, String problem) {
        if (mDataRoot == null) return;
        StringBuilder report = new StringBuilder();
        String version = "?";
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            version = info.versionName + " (" + info.versionCode + ")";
        } catch (Exception ignored) {
        }
        report.append("Liberty Recompiled for Android ").append(version).append('\n');
        report.append("time: ").append(new java.util.Date()).append('\n');
        report.append("device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(" (").append(Build.DEVICE).append(", board ").append(Build.BOARD)
                .append(", hardware ").append(Build.HARDWARE).append(")\n");
        if (Build.VERSION.SDK_INT >= 31) {
            report.append("soc: ").append(Build.SOC_MANUFACTURER).append(' ')
                    .append(Build.SOC_MODEL).append('\n');
        }
        report.append("android: ").append(Build.VERSION.RELEASE).append(" (API ")
                .append(Build.VERSION.SDK_INT).append(")\n");
        report.append("abis: ").append(String.join(", ", Build.SUPPORTED_ABIS)).append('\n');
        try {
            report.append("page size: ")
                    .append(Os.sysconf(android.system.OsConstants._SC_PAGESIZE)).append('\n');
        } catch (Exception ignored) {
        }
        String kgsl = readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        report.append("kgsl gpu: ").append(kgsl != null ? kgsl : "(not readable or not Adreno)")
                .append('\n');
        report.append("driver.txt: ")
                .append(mDriverText == null ? "(none)" : "\"" + mDriverText + "\"")
                .append(" -> ").append(mDriverMode).append('\n');
        report.append("driver status: ").append(driverStatus).append('\n');
        if (mDebugLog) {
            report.append("debug log: ")
                    .append(mDebugLogFile != null ? mDebugLogFile.getAbsolutePath() : "could not start")
                    .append('\n');
        }
        report.append("result: ").append(problem == null ? "driver usable, starting the game"
                : "cannot start: " + problem.replace('\n', ' ')).append('\n');
        try (OutputStream out = new FileOutputStream(new File(mDataRoot, LAUNCH_REPORT))) {
            out.write(report.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "writing the launch report failed", e);
        }
        Log.i(TAG, "launch report:\n" + report);
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        SDLSurface surface = super.createSDLSurface(context);
        if (mSurfaceWidth > 0 && mSurfaceHeight > 0) {
            surface.getHolder().setFixedSize(mSurfaceWidth, mSurfaceHeight);
            Log.i(TAG, "fixed surface " + mSurfaceWidth + "x" + mSurfaceHeight);
        }
        return surface;
    }

    @Override
    protected String[] getArguments() {
        return mArguments;
    }

    /**
     * SDL re-requests the orientation when it creates its window. It reads the
     * SDL_ORIENTATIONS hint from application-level SDL_ENV.* metadata only, so
     * the manifest's activity-level entry never reached it: with no hint and a
     * resizable window it asked for FULL_USER, and phones held upright turned
     * the game to portrait (seen on a moto edge 30 fusion and a Samsung).
     * The game is landscape only, in either direction.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        super.setOrientationBis(w, h, resizable, "LandscapeLeft LandscapeRight");
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    // Replaces any matching "--name=..." line in arguments with the new value.
    private static void setArgument(List<String> arguments, String name, String value) {
        String prefix = "--" + name + "=";
        arguments.removeIf(a -> a.startsWith(prefix));
        arguments.add(prefix + value);
    }

    // The launcher's optimization, controls and performance test settings replace
    // these cvars' lines in args.txt for this run (the file itself is left as it is).
    private void applyPerformanceTestArguments(List<String> arguments) {
        Intent intent = getIntent();
        if (intent == null || !intent.hasExtra(EXTRA_SHADOWS_OFF)) return;
        boolean shadowsOff = intent.getBooleanExtra(EXTRA_SHADOWS_OFF, false);
        // 0 = off.
        int water = Math.max(0, Math.min(intent.getIntExtra(EXTRA_WATER_REFLECTION_INTERVAL, 1), 3));
        int environment =
                Math.max(0, Math.min(intent.getIntExtra(EXTRA_OTHER_REFLECTION_INTERVAL, 1), 3));
        setArgument(arguments, "gta4_native_shadow_interval", shadowsOff ? "0" : "1");
        setArgument(arguments, "android_gpu_turbo",
                String.valueOf(intent.getBooleanExtra(EXTRA_GPU_TURBO, false)));
        // Only adds: safe mode can also come from args.txt (scripts/regress.sh --safe).
        if (intent.getBooleanExtra(EXTRA_SAFE_MODE, false)) {
            setArgument(arguments, "gta4_safe_mode", "true");
        }
        setArgument(arguments, "android_thermal_guard",
                String.valueOf(intent.getBooleanExtra(EXTRA_THERMAL_GUARD, false)));
        if (intent.getBooleanExtra(EXTRA_HALF_DRAW_DISTANCE, false)) {
            // Fixed: the dynamic controller would lower it further.
            setArgument(arguments, "gta4_draw_distance_scale", "0.5");
            setArgument(arguments, "gta4_dynamic_draw_distance", "false");
        }
        setArgument(arguments, "gta4_native_water_reflection_interval", String.valueOf(water));
        setArgument(arguments, "gta4_native_environment_reflection_interval",
                String.valueOf(environment));

        // Resolution & graphics overrides ("default" / -1 leaves the in-game Display menu in charge).
        int heightCap = intent.getIntExtra(EXTRA_OUTPUT_HEIGHT_CAP, -1);
        if (heightCap >= 0) {
            setArgument(arguments, "gta4_output_height_cap", String.valueOf(heightCap));
        }
        String upscaler = intent.getStringExtra(EXTRA_UPSCALER);
        if (upscaler != null && !upscaler.isEmpty() && !"default".equals(upscaler)) {
            if ("native".equals(upscaler)) {
                setArgument(arguments, "gta4_native_upscaler", "native");
            } else if (upscaler.startsWith("fsr1_")) {
                setArgument(arguments, "gta4_native_upscaler", "fsr1");
                setArgument(arguments, "gta4_fsr1_quality", upscaler.substring(5));
            }
        }
        String antiAliasing = intent.getStringExtra(EXTRA_ANTI_ALIASING);
        if (antiAliasing != null && !antiAliasing.isEmpty() && !"default".equals(antiAliasing)) {
            setArgument(arguments, "gta4_native_anti_aliasing", antiAliasing);
        }
        int frameLimit = intent.getIntExtra(EXTRA_FRAME_LIMIT, -1);
        if (frameLimit >= 0) {
            setArgument(arguments, "gta4_frame_limit", String.valueOf(frameLimit));
        }
        String presentMode = intent.getStringExtra(EXTRA_PRESENT_MODE);
        if (presentMode != null && !presentMode.isEmpty() && !"default".equals(presentMode)) {
            setArgument(arguments, "gta4_present_mode", presentMode);
        }
        String motionBlur = intent.getStringExtra(EXTRA_MOTION_BLUR);
        if ("true".equals(motionBlur) || "false".equals(motionBlur)) {
            setArgument(arguments, "gta4_motion_blur", motionBlur);
        }
        int shadowMapSize = intent.getIntExtra(EXTRA_SHADOW_MAP_SIZE, -1);
        if (shadowMapSize >= 256) {
            setArgument(arguments, "gta4_shadow_map_base_size", String.valueOf(shadowMapSize));
        }
        String reflRes = intent.getStringExtra(EXTRA_REFLECTION_RESOLUTION);
        if (reflRes != null && !reflRes.isEmpty() && !"default".equals(reflRes)) {
            setArgument(arguments, "gta4_reflection_resolution", reflRes);
        }

        // World / population density (CPU optimization).
        String traffic = intent.getStringExtra(EXTRA_TRAFFIC_DENSITY);
        if (traffic != null && !traffic.isEmpty() && !"default".equals(traffic)) {
            setArgument(arguments, "gta4_traffic_density_scale", traffic);
        }
        String parked = intent.getStringExtra(EXTRA_PARKED_CAR_DENSITY);
        if (parked != null && !parked.isEmpty() && !"default".equals(parked)) {
            setArgument(arguments, "gta4_parked_car_density_scale", parked);
        }
        String peds = intent.getStringExtra(EXTRA_PED_DENSITY);
        if (peds != null && !peds.isEmpty() && !"default".equals(peds)) {
            setArgument(arguments, "gta4_ped_density_scale", peds);
            setArgument(arguments, "gta4_scenario_ped_density_scale", peds);
        }
        if (intent.getBooleanExtra(EXTRA_SKIP_INTRO, false)) {
            setArgument(arguments, "gta4_skip_intro", "true");
        }

        // On-screen touch controls.
        String touchControls = intent.getStringExtra(EXTRA_TOUCH_CONTROLS);
        if (touchControls != null && !touchControls.isEmpty()) {
            setArgument(arguments, "touch_controls", touchControls);
        }
        String touchLayout = intent.getStringExtra(EXTRA_TOUCH_LAYOUT);
        if (touchLayout != null && !touchLayout.isEmpty()) {
            setArgument(arguments, "gta4_touch_layout", touchLayout);
        }
        if (intent.hasExtra(EXTRA_TOUCH_SCALE)) {
            float scale = Math.max(0.5f, Math.min(1.8f, intent.getFloatExtra(EXTRA_TOUCH_SCALE, 1.0f)));
            setArgument(arguments, "gta4_touch_scale", String.format(Locale.US, "%.2f", scale));
        }
        if (intent.hasExtra(EXTRA_TOUCH_OPACITY)) {
            float opacity = Math.max(0.15f, Math.min(1.5f, intent.getFloatExtra(EXTRA_TOUCH_OPACITY, 1.0f)));
            setArgument(arguments, "gta4_touch_opacity", String.format(Locale.US, "%.2f", opacity));
        }
        if (intent.hasExtra(EXTRA_TOUCH_EDIT_BUTTON)) {
            setArgument(arguments, "gta4_touch_edit_button",
                    String.valueOf(intent.getBooleanExtra(EXTRA_TOUCH_EDIT_BUTTON, true)));
        }
    }

    private void prepareEnvironment() {
        File external = getExternalFilesDir(null);
        File dataRoot = external != null ? external : getFilesDir();
        mDataRoot = dataRoot;
        File resources = new File(getFilesDir(), RESOURCES);
        try {
            syncResources(this);
        } catch (IOException e) {
            Log.e(TAG, "copying bundled resources failed", e);
        }
        setenv("XDG_DATA_HOME", dataRoot.getAbsolutePath());
        setenv("HOME", dataRoot.getAbsolutePath());
        setenv("REX_RESOURCES_DIR", resources.getAbsolutePath());
        // Turnip's GMEM (tiled) mode loses ~15% on this renderer's many small
        // passes and resolves; direct system-memory rendering is faster on the
        // Adreno 650. env.txt may override it.
        setenv("TU_DEBUG", "sysmem");
        applyEnvironmentFile(new File(dataRoot, "env.txt"));
        File argsFile = new File(dataRoot, "args.txt");
        if (!argsFile.isFile()) {
            // First launch: start from the tuned handheld profile bundled in
            // the APK; the copy stays editable next to LibertyRecomp/.
            try {
                copyAssetTree(getAssets(), DEFAULT_ARGS, argsFile);
            } catch (IOException e) {
                Log.e(TAG, "writing default args failed", e);
            }
        }
        migrateArguments(argsFile);
        migrateConfig(new File(new File(dataRoot, "LibertyRecomp"), "native.toml"));
        List<String> arguments = new ArrayList<>(Arrays.asList(readArguments(argsFile)));
        // The runtime's own log (warnings and errors at the default level) goes
        // to logcat and Liberty Recompiled/logs, and ends up in crash reports.
        // Both switches together: categories without --diagnostics=true make
        // the runtime refuse to start.
        boolean diagnosticsSet = false;
        for (String argument : arguments) {
            if (argument.startsWith("--diagnostics")) diagnosticsSet = true;
        }
        // "Play (Debug Log)" from the launcher: the runtime logs at info level
        // and the whole process log is recorded into files/debug_logs/.
        applyPerformanceTestArguments(arguments);
        mDebugLog = getIntent() != null && getIntent().getBooleanExtra(EXTRA_DEBUG_LOG, false);
        if (mDebugLog) {
            arguments.removeIf(a -> a.startsWith("--diagnostics") || a.startsWith("--log_level"));
            diagnosticsSet = false;
            arguments.add("--log_level=info");
            mDebugLogFile = DebugLog.start(dataRoot);
        }
        if (!diagnosticsSet) {
            arguments.add("--diagnostics=true");
            arguments.add("--diagnostics_categories=logging");
        }
        addInstallSources(new File(dataRoot, "install"), arguments);
        for (int i = arguments.size() - 1; i >= 0; --i) {
            String argument = arguments.get(i);
            if (!argument.startsWith(SURFACE_ARGUMENT)) continue;
            arguments.remove(i);  // Java-side setting; the runtime does not know it.
            String[] size = argument.substring(SURFACE_ARGUMENT.length()).split("x");
            try {
                if (size.length == 2) {
                    mSurfaceWidth = Integer.parseInt(size[0].trim());
                    mSurfaceHeight = Integer.parseInt(size[1].trim());
                }
            } catch (NumberFormatException e) {
                Log.w(TAG, "bad " + argument);
            }
        }
        mArguments = arguments.toArray(new String[0]);
        String driver = readFirstLine(new File(dataRoot, "driver.txt"));
        mDriverText = driver;
        String lower = driver == null ? "" : driver.toLowerCase(Locale.ROOT);
        if (lower.startsWith(DriverBridge.CUSTOM_PREFIX)) {
            mDriverMode = DriverBridge.CUSTOM_PREFIX
                    + driver.substring(DriverBridge.CUSTOM_PREFIX.length()).trim();
        } else if (lower.equals(DriverBridge.SYSTEM)) {
            mDriverMode = DriverBridge.SYSTEM;
        } else if (!lower.isEmpty() && !lower.equals(DriverBridge.TURNIP)) {
            Log.w(TAG, "unknown driver.txt value \"" + driver + "\", using Turnip");
        }
        Log.i(TAG, "data=" + dataRoot + " resources=" + resources
                + " args=" + mArguments.length + " driver=" + mDriverMode);
    }

    /**
     * Optional NAME=value lines (e.g. Turnip's TU_DEBUG) exported before the
     * Vulkan driver loads; '#' starts a comment.
     */
    private static void applyEnvironmentFile(File file) {
        if (!file.isFile()) {
            return;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                line = cleanLine(line);
                int equals = line.indexOf('=');
                if (line.isEmpty() || line.startsWith("#") || equals <= 0) {
                    continue;
                }
                String name = line.substring(0, equals).trim();
                String value = line.substring(equals + 1).trim();
                setenv(name, value);
                Log.i(TAG, "env " + name + "=" + value);
            }
        } catch (IOException e) {
            Log.e(TAG, "reading " + file + " failed", e);
        }
    }

    /**
     * The SDL file picker returns content:// URIs the installer cannot read, so
     * sources are taken from files/install/ (writable over USB without any
     * storage permission): the first *.iso is the disc, any other file the
     * title update. Explicit --install_* lines in args.txt win.
     */
    private static void addInstallSources(File dir, List<String> arguments) {
        if (!dir.isDirectory() && !dir.mkdirs()) {
            return;
        }
        for (String argument : arguments) {
            if (argument.startsWith("--install_")) {
                return;
            }
        }
        File[] files = dir.listFiles();
        if (files == null) {
            return;
        }
        File disc = null;
        File update = null;
        for (File file : files) {
            if (!file.isFile() || file.getName().startsWith(".")) {
                continue;
            }
            if (file.getName().toLowerCase(java.util.Locale.ROOT).endsWith(".iso")) {
                if (disc == null) disc = file;
            } else if (update == null || file.length() > update.length()) {
                update = file;
            }
        }
        if (disc != null) {
            arguments.add("--install_game_source=" + disc.getAbsolutePath());
            Log.i(TAG, "install disc " + disc);
        }
        if (update != null) {
            arguments.add("--install_update_source=" + update.getAbsolutePath());
            Log.i(TAG, "install title update " + update);
        }
    }

    private static void setenv(String name, String value) {
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.e(TAG, "setenv " + name + " failed", e);
        }
    }

    /**
     * Re-copies the bundled resources into files/Resources whenever the
     * installed APK changes, and returns that folder. Shared with the
     * launcher's installer, which needs the RPF key from it.
     */
    static synchronized File syncResources(Context context) throws IOException {
        File target = new File(context.getFilesDir(), RESOURCES);
        String stamp;
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            stamp = info.versionCode + ":" + info.lastUpdateTime;
        } catch (Exception e) {
            stamp = "unknown";
        }
        File stampFile = new File(target, RESOURCES_STAMP);
        if (stamp.equals(readFirstLine(stampFile))) {
            return target;
        }
        deleteRecursively(target);
        copyAssetTree(context.getAssets(), RESOURCES, target);
        try (OutputStream out = new FileOutputStream(stampFile)) {
            out.write(stamp.getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "bundled resources copied to " + target);
        return target;
    }

    private static void copyAssetTree(AssetManager assets, String path, File target)
            throws IOException {
        String[] children = assets.list(path);
        if (children == null || children.length == 0) {
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                throw new IOException("cannot create " + parent);
            }
            try (InputStream in = assets.open(path);
                 OutputStream out = new FileOutputStream(target)) {
                byte[] buffer = new byte[64 * 1024];
                int read;
                while ((read = in.read(buffer)) > 0) {
                    out.write(buffer, 0, read);
                }
            }
            return;
        }
        if (!target.isDirectory() && !target.mkdirs()) {
            throw new IOException("cannot create " + target);
        }
        for (String child : children) {
            copyAssetTree(assets, path + "/" + child, new File(target, child));
        }
    }

    private static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                deleteRecursively(child);
            }
        }
        if (file.exists() && !file.delete()) {
            Log.w(TAG, "cannot delete " + file);
        }
    }

    private static String readFirstLine(File file) {
        if (!file.isFile()) {
            return null;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line = reader.readLine();
            return line == null ? null : cleanLine(line);
        } catch (IOException e) {
            return null;
        }
    }

    /**
     * Trims a line of a settings file, including the byte-order mark some
     * editors (Windows Notepad among them) put at the start of a file.
     */
    private static String cleanLine(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    /**
     * Earlier defaults replaced in args.txt files copied by older versions.
     * Only the exact old line is rewritten; edited values are left alone.
     */
    private static final String[][] ARGUMENT_MIGRATIONS = {
            // 0.5.7.9: dynamic draw distance floor 0.80 (0.75 broke dynamic
            // shadows; 0.85 was an interim default of test builds).
            {"--gta4_dynamic_draw_distance_min=0.75", "--gta4_dynamic_draw_distance_min=0.80"},
            {"--gta4_dynamic_draw_distance_min=0.85", "--gta4_dynamic_draw_distance_min=0.80"},
            // 0.5.9.1: the in-game Display menu owns these settings (their
            // Android defaults are now built in). Copied default lines
            // outranked its saved choices on every launch; a null target drops
            // the line. Edited values stay.
            {"--gta4_native_upscaler=native", null},
            {"--gta4_native_anti_aliasing=fxaa", null},
            {"--gta4_draw_distance_scale=1.0", null},
            {"--gta4_shadow_map_base_size=256", null},
            {"--gta4_reflection_resolution=original", null},
            {"--gta4_frame_limit=30", null},
            {"--gta4_motion_blur=false", null},
            {"# Native 720p (the console's resolution); the presenter scales it to the panel.", null},
            {"--gta4_output_height_cap=720", null},
            {"# 30 FPS with VSync: 30 divides the 60 Hz panel evenly.", null},
            {"--gta4_present_mode=vsync", null},
            {"--gta4_fsr1_quality=quality", null},
    };

    /**
     * Lines the runtime saved into its config from those old launch defaults
     * (it saves every non-default value); the Display menu never writes them.
     * native.toml's cap kept capping the menu's resolution choice at 720 lines.
     */
    private static final String[] CONFIG_LINE_REMOVALS = {
            "gta4_output_height_cap = 720",
    };

    /**
     * Saved values reset once, on the first launch of 0.5.9.1: until then the
     * launch defaults overrode them, so a heavy choice made in the Display
     * menu never took effect (a 1024 shadow base is a 5120x5120 atlas, ~10
     * FPS on an Adreno 650). Afterwards the menu's choices apply and stay.
     */
    private static final String[] CONFIG_ONE_TIME_RESETS = {
            "gta4_shadow_map_base_size", "gta4_reflection_resolution",
    };
    private static final String CONFIG_RESET_MARKER = ".display_settings_0591";

    private static void migrateConfig(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (String removal : CONFIG_LINE_REMOVALS) {
                changed |= lines.removeIf(line -> cleanLine(line).equals(removal));
            }
            File marker = new File(file.getParentFile(), CONFIG_RESET_MARKER);
            if (!marker.exists()) {
                for (String key : CONFIG_ONE_TIME_RESETS) {
                    changed |= lines.removeIf(line -> {
                        String clean = cleanLine(line);
                        return clean.startsWith(key + " =") || clean.startsWith(key + "=");
                    });
                }
                try {
                    marker.createNewFile();
                } catch (IOException e) {
                    Log.w(TAG, "cannot create " + marker, e);
                }
            }
            if (changed) {
                Files.write(file.toPath(), lines, StandardCharsets.UTF_8);
                Log.i(TAG, "removed old launch defaults from " + file);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    private static void migrateArguments(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (int i = lines.size() - 1; i >= 0; --i) {
                for (String[] migration : ARGUMENT_MIGRATIONS) {
                    if (cleanLine(lines.get(i)).equals(migration[0])) {
                        if (migration[1] == null) {
                            lines.remove(i);
                        } else {
                            lines.set(i, migration[1]);
                        }
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) {
                Files.write(file.toPath(), lines, StandardCharsets.UTF_8);
                Log.i(TAG, "updated old defaults in " + file);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    /** One argument per line; blank lines and lines starting with '#' are skipped. */
    private static String[] readArguments(File file) {
        List<String> arguments = new ArrayList<>();
        if (file.isFile()) {
            try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                    new FileInputStream(file), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    line = cleanLine(line);
                    if (!line.isEmpty() && !line.startsWith("#")) {
                        arguments.add(line);
                    }
                }
            } catch (IOException e) {
                Log.w(TAG, "cannot read " + file, e);
            }
        }
        return arguments.toArray(new String[0]);
    }

    @SuppressWarnings("deprecation")
    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }
}

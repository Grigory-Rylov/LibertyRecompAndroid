package com.libertyrecomp;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The launcher's settings catalog (the v486 "Настройки игры" form): the cvars
 * the player may tune from the launcher, each with a label and the values the
 * engine accepts. Save merges the choices into args.txt next to
 * LibertyRecomp/, which LibertyActivity reads on every launch.
 *
 * <p>Merge rules: a line whose cvar is in the catalog is replaced in place by
 * the chosen value (duplicates beyond the first are dropped); every other
 * line - comments, env lines, cvars the launcher does not manage (the rus dub
 * path among them) - is left exactly as it is. Catalog cvars not present in
 * the file are appended at the end. Before the first save the original file
 * is copied to args.before-custom-v1.txt once and never overwritten.</p>
 *
 * <p>Pure Java on purpose: no Android classes, so the logic can be compiled
 * and reasoned about outside the app.</p>
 */
public final class SettingsCatalog {

    /** One row of the catalog: cvar, label, default, and the accepted values. */
    public static final class Entry {
        public final String name;
        public final String label;
        public final String defaultValue;
        public final String[] values;

        Entry(String name, String label, String defaultValue, String... values) {
            this.name = name;
            this.label = label;
            this.defaultValue = defaultValue;
            this.values = values;
        }

        /** Whether this exact value string is allowed for the cvar. */
        public boolean accepts(String value) {
            for (String candidate : values) {
                if (candidate.equals(value)) return true;
            }
            return false;
        }
    }

    private static final String[] DENSITY_VALUES = {"0.25", "0.5", "0.75", "1.0"};
    private static final String[] SWITCH_VALUES = {"false", "true"};

    /** Labels follow the v486 catalog; frame_wait_sleep is this fork's cvar. */
    public static final Entry[] CATALOG = {
            new Entry("gta4_radar_scale", "Размер миникарты (радара)", "1.0",
                    "0.25", "0.4", "0.5", "0.65", "0.75", "0.85", "1.0", "1.15", "1.25",
                    "1.4", "1.6", "1.8", "2.0", "2.25", "2.5", "2.8", "3.0", "3.5"),
            new Entry("gta4_cas_sharpness", "Резкость CAS", "0.90",
                    "0.0", "0.5", "0.90", "1.10", "1.5"),
            new Entry("gta4_3d_resolution_scale",
                    "Масштаб 3D (1.0 — 100%, нужен перезапуск)", "1.0",
                    "0.50", "0.75", "0.85", "1.0"),
            new Entry("gta4_shadow_map_base_size", "Разрешение теней", "256",
                    "64", "128", "256", "512"),
            new Entry("gta4_native_shadow_interval",
                    "Солнечные тени (0 — выкл., 1 — каждый кадр)", "1", "0", "1"),
            new Entry("gta4_frame_wait_sleep",
                    "Сон вместо спинна при ожидании кадра", "true", SWITCH_VALUES),
            new Entry("gta4_frame_limit", "Лимит FPS (0 — без лимита)", "30",
                    "30", "40", "60", "0"),
            new Entry("gta4_draw_distance_scale", "Дальность прорисовки", "1.0",
                    "0.5", "0.75", "1.0", "1.25", "1.5"),
            new Entry("gta4_traffic_density_scale", "Плотность транспорта", "1.0",
                    DENSITY_VALUES),
            new Entry("gta4_ped_density_scale", "Плотность пешеходов", "1.0",
                    DENSITY_VALUES),
            new Entry("gta4_motion_blur", "Размытие движения", "false", SWITCH_VALUES),
            new Entry("gta4_touch_layout", "Раскладка управления", "context",
                    "context", "gamepad"),
    };

    /** The one-time backup taken before the launcher first rewrites args.txt. */
    static final String BACKUP_NAME = "args.before-custom-v1.txt";

    private SettingsCatalog() {
    }

    private static String cleanLine(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    /** The catalog entry of a cvar name, or null when the launcher does not manage it. */
    public static Entry find(String name) {
        for (Entry entry : CATALOG) {
            if (entry.name.equals(name)) return entry;
        }
        return null;
    }

    /**
     * Current value of one entry in args.txt: the last valid {@code --name=value}
     * line wins (the runtime applies arguments in file order); a missing or
     * invalid line falls back to the catalog default, so the dialog always
     * opens on a selectable value.
     */
    public static String readValue(File argsFile, Entry entry) {
        String value = readValues(argsFile).get(entry.name);
        return entry.accepts(value) ? value : entry.defaultValue;
    }

    /** The {@code --name=value} pairs found in args.txt (all cvars, last line wins). */
    private static Map<String, String> readValues(File argsFile) {
        Map<String, String> values = new LinkedHashMap<>();
        if (argsFile == null || !argsFile.isFile()) return values;
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new java.io.FileInputStream(argsFile), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                line = cleanLine(line);
                if (!line.startsWith("--")) continue;
                int equals = line.indexOf('=');
                if (equals <= 2) continue;
                values.put(line.substring(2, equals), line.substring(equals + 1));
            }
        } catch (java.io.IOException ignored) {
        }
        return values;
    }

    /**
     * Values for the dialog: catalog default overridden by every valid line
     * found in args.txt.
     */
    public static Map<String, String> readCurrentValues(File argsFile) {
        Map<String, String> values = new LinkedHashMap<>();
        for (Entry entry : CATALOG) {
            values.put(entry.name, readValue(argsFile, entry));
        }
        return values;
    }

    /**
     * Merges the chosen values into args.txt (created when absent), backing the
     * original up once first. Unknown lines keep their place and content.
     */
    public static void save(File argsFile, Map<String, String> chosen) throws java.io.IOException {
        if (argsFile == null) throw new java.io.IOException("no args.txt path");
        // Validate: an unknown cvar or a value outside its list is a bug in the
        // dialog, not something to write into the game's launch file.
        for (Entry entry : CATALOG) {
            String value = chosen.get(entry.name);
            if (value != null && !entry.accepts(value)) {
                throw new java.io.IOException("bad value for " + entry.name + ": " + value);
            }
        }
        List<String> lines = new ArrayList<>();
        if (argsFile.isFile()) {
            backupOnce(argsFile);
            try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                    new java.io.FileInputStream(argsFile), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    lines.add(line.replace("\uFEFF", ""));
                }
            }
        }
        java.util.Set<String> placed = new java.util.HashSet<>();
        for (int i = 0; i < lines.size(); ++i) {
            String clean = cleanLine(lines.get(i));
            if (!clean.startsWith("--")) continue;
            int equals = clean.indexOf('=');
            if (equals <= 2) continue;
            Entry entry = find(clean.substring(2, equals));
            if (entry == null) continue;  // not ours: keep the user's line untouched
            String value = chosen.get(entry.name);
            if (value == null || !entry.accepts(value)) value = entry.defaultValue;
            if (placed.contains(entry.name)) {
                lines.remove(i);  // duplicate catalog line: the first one carries the value
                --i;
                continue;
            }
            placed.add(entry.name);
            lines.set(i, "--" + entry.name + "=" + value);
        }
        List<String> appended = new ArrayList<>();
        for (Entry entry : CATALOG) {
            if (placed.contains(entry.name)) continue;
            String value = chosen.get(entry.name);
            appended.add("--" + entry.name + "="
                    + (entry.accepts(value) ? value : entry.defaultValue));
        }
        if (!appended.isEmpty()) {
            if (!lines.isEmpty() && !cleanLine(lines.get(lines.size() - 1)).isEmpty()) {
                lines.add("");
            }
            lines.add("# Launcher settings (Настройки игры)");
            lines.addAll(appended);
        }
        File parent = argsFile.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            throw new java.io.IOException("cannot create " + parent);
        }
        // Atomic-ish: write beside and move over, so a crash cannot truncate
        // the only copy of the launch arguments.
        File tmp = new File(argsFile.getAbsolutePath() + ".new");
        Files.write(tmp.toPath(), lines, StandardCharsets.UTF_8);
        try {
            Files.move(tmp.toPath(), argsFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
        } catch (java.io.IOException plainMoveFallback) {
            // Some filesystems (FUSE on Android/data) refuse ATOMIC_MOVE.
            Files.move(tmp.toPath(), argsFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }

    /** Copy args.txt to args.before-custom-v1.txt once (only when no backup yet). */
    private static void backupOnce(File argsFile) throws java.io.IOException {
        File backup = new File(argsFile.getParentFile(), BACKUP_NAME);
        if (backup.exists()) return;
        Files.copy(argsFile.toPath(), backup.toPath(), StandardCopyOption.COPY_ATTRIBUTES);
    }
}

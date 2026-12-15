package org.dmcrecomp.port;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Manages built-in and user-imported Adrenotools Vulkan/Turnip drivers (.zip).
 *
 * Extracted drivers live strictly inside app-private storage (<filesDir>/drivers/<id>/)
 * so Android's dynamic linker (via libadrenotools) can dlopen them safely on API 29+.
 */
public final class VulkanDriverManager {

    public static final String ID_BUNDLED_TURNIP = "bundled_turnip";
    public static final String ID_SYSTEM         = "system";

    private static final String DRIVERS_SUBDIR   = "drivers";
    private static final String MANIFEST_FILE    = "drivers.json";
    private static final long   MAX_UNPACK_BYTES = 256L * 1024L * 1024L;
    private static final int    MAX_ZIP_ENTRIES  = 256;
    private static final int    MAX_META_BYTES   = 1024 * 1024;

    private static int sImportSeq = 0;

    public static final class DriverEntry {
        public final String id;
        public final int    mode;
        public final String name;
        public final String driverVersion;
        public final String author;
        public final String description;
        public final String libraryName;
        public final String driverDir;
        public final String zipFileName;
        public final long   addedAt;

        public DriverEntry(String id,
                           int mode,
                           String name,
                           String driverVersion,
                           String author,
                           String description,
                           String libraryName,
                           String driverDir,
                           String zipFileName,
                           long addedAt) {
            this.id            = id;
            this.mode          = mode;
            this.name          = name;
            this.driverVersion = driverVersion != null ? driverVersion : "";
            this.author        = author != null ? author : "";
            this.description   = description != null ? description : "";
            this.libraryName   = libraryName != null ? libraryName : "";
            this.driverDir     = driverDir != null ? driverDir : "";
            this.zipFileName   = zipFileName != null ? zipFileName : "";
            this.addedAt       = addedAt;
        }

        public boolean isCustom() {
            return mode == NativeEngineBridge.VK_DRIVER_CUSTOM;
        }

        public String dropdownLabel() {
            if (!isCustom()) {
                return name;
            }
            if (!driverVersion.isEmpty()
                    && !name.toLowerCase(Locale.US).contains(driverVersion.toLowerCase(Locale.US))) {
                return name + " (" + driverVersion + ")";
            }
            return name;
        }

        public String detailText(boolean adrenoPresent) {
            if (mode == NativeEngineBridge.VK_DRIVER_BUNDLED_TURNIP) {
                return adrenoPresent
                        ? "Active: Bundled Mesa 26 Turnip (Adreno KGSL detected)"
                        : "Active: Bundled Turnip (no Adreno KGSL — will use System Vulkan)";
            }
            if (mode == NativeEngineBridge.VK_DRIVER_SYSTEM) {
                return "Active: Android System Vulkan driver (Turnip / adrenotools bypassed)";
            }
            StringBuilder sb = new StringBuilder();
            sb.append("Active custom driver: ").append(libraryName);
            if (!driverVersion.isEmpty()) {
                sb.append(" • ").append(driverVersion);
            }
            if (!author.isEmpty()) {
                sb.append(" • by ").append(author);
            }
            if (!adrenoPresent) {
                sb.append("\nWarning: /dev/kgsl-3d0 not detected (custom Turnip requires Qualcomm Adreno)");
            }
            return sb.toString();
        }
    }

    private VulkanDriverManager() {}

    public static boolean isAdrenoDevice() {
        return new File("/dev/kgsl-3d0").exists();
    }

    private static File getDriversRoot(Context context) {
        File dir = new File(context.getFilesDir(), DRIVERS_SUBDIR);
        if (!dir.exists()) {
            //noinspection ResultOfMethodCallIgnored
            dir.mkdirs();
        }
        return dir;
    }

    /** Returns built-in entries followed by all valid imported custom drivers. */
    public static synchronized List<DriverEntry> listDrivers(Context context) {
        List<DriverEntry> result = new ArrayList<>();
        result.add(new DriverEntry(
                ID_BUNDLED_TURNIP,
                NativeEngineBridge.VK_DRIVER_BUNDLED_TURNIP,
                "Bundled Turnip (Mesa 26 • Default)",
                "Mesa 26",
                "Bundled",
                "",
                "libvulkan_turnip.so",
                "",
                "",
                0L));
        result.add(new DriverEntry(
                ID_SYSTEM,
                NativeEngineBridge.VK_DRIVER_SYSTEM,
                "System Vulkan Driver (Stock)",
                "",
                "System",
                "",
                "libvulkan.so",
                "",
                "",
                0L));

        List<DriverEntry> custom = readCustomManifest(context);
        List<DriverEntry> validCustom = new ArrayList<>();
        boolean pruned = false;
        for (DriverEntry e : custom) {
            File soFile = new File(e.driverDir, e.libraryName);
            if (soFile.isFile() && soFile.length() > 64L) {
                validCustom.add(e);
            } else {
                pruned = true;
            }
        }
        if (pruned) {
            writeCustomManifest(context, validCustom);
        }
        result.addAll(validCustom);
        return result;
    }

    /** Finds a driver by ID, falling back to Bundled Turnip if not found. */
    public static DriverEntry findById(List<DriverEntry> drivers, String id) {
        if (id != null && !id.isEmpty()) {
            for (DriverEntry e : drivers) {
                if (id.equals(e.id)) {
                    return e;
                }
            }
        }
        return drivers.get(0);
    }

    /**
     * Imports an Adrenotools driver .zip from a SAF document URI, extracts all valid
     * arm64-v8a ELF .so files into app-private storage, parses meta.json if present,
     * and persists it into the driver manifest.
     */
    public static synchronized DriverEntry importFromUri(Context context, Uri zipUri) throws IOException {
        if (zipUri == null) {
            throw new IOException("No driver archive selected");
        }
        String zipDisplayName = queryDisplayName(context, zipUri);
        File root = getDriversRoot(context);

        long now = System.currentTimeMillis();
        int seq = ++sImportSeq;
        String id = "drv_" + now + "_" + seq;
        File stagingDir = new File(root, ".tmp_" + id);
        if (stagingDir.exists()) {
            deleteRecursive(stagingDir);
        }
        if (!stagingDir.mkdirs()) {
            throw new IOException("Failed creating temporary driver directory");
        }

        boolean success = false;
        try {
            ContentResolver cr = context.getContentResolver();
            InputStream rawIn = cr.openInputStream(zipUri);
            if (rawIn == null) {
                throw new IOException("Unable to open selected file");
            }

            String metaJsonText = null;
            List<File> extractedArm64Sos = new ArrayList<>();
            int skippedNonArm64 = 0;

            try (BufferedInputStream bin = new BufferedInputStream(rawIn, 65536)) {
                bin.mark(4);
                byte[] sig = new byte[4];
                int sigRead = readFully(bin, sig, 4);
                bin.reset();
                if (sigRead < 4 || sig[0] != 'P' || sig[1] != 'K'
                        || !((sig[2] == 3 && sig[3] == 4) || (sig[2] == 5 && sig[3] == 6))) {
                    throw new IOException("Selected file is not a valid .zip archive (" + zipDisplayName + ")");
                }

                long totalBytes = 0L;
                int entryCount = 0;
                byte[] buf = new byte[32768];

                try (ZipInputStream zis = new ZipInputStream(bin)) {
                    ZipEntry ze;
                    while ((ze = zis.getNextEntry()) != null) {
                        if (++entryCount > MAX_ZIP_ENTRIES) {
                            throw new IOException("Driver ZIP has too many entries");
                        }
                        if (ze.isDirectory()) {
                            zis.closeEntry();
                            continue;
                        }
                        String rawName = ze.getName();
                        if (rawName == null || rawName.isEmpty() || rawName.contains("..")) {
                            zis.closeEntry();
                            continue;
                        }
                        String baseName = extractBaseName(rawName);
                        if (baseName.isEmpty() || baseName.startsWith(".")) {
                            zis.closeEntry();
                            continue;
                        }
                        String lower = baseName.toLowerCase(Locale.US);

                        if ("meta.json".equals(lower)) {
                            ByteArrayOutputStream baos = new ByteArrayOutputStream();
                            int n;
                            while ((n = zis.read(buf)) > 0) {
                                totalBytes += n;
                                if (totalBytes > MAX_UNPACK_BYTES || baos.size() + n > MAX_META_BYTES) {
                                    throw new IOException("meta.json exceeds size limit");
                                }
                                baos.write(buf, 0, n);
                            }
                            if (metaJsonText == null) {
                                metaJsonText = new String(baos.toByteArray(), StandardCharsets.UTF_8);
                            }
                        } else if (lower.endsWith(".so")) {
                            File tmpSo = new File(stagingDir, ".cand_" + entryCount + "_" + sanitizeFileName(baseName));
                            try (FileOutputStream fos = new FileOutputStream(tmpSo)) {
                                int n;
                                while ((n = zis.read(buf)) > 0) {
                                    totalBytes += n;
                                    if (totalBytes > MAX_UNPACK_BYTES) {
                                        throw new IOException("Driver ZIP exceeds 256 MB uncompressed limit");
                                    }
                                    fos.write(buf, 0, n);
                                }
                            }
                            if (isArm64Elf(tmpSo)) {
                                File finalSo = new File(stagingDir, sanitizeFileName(baseName));
                                if (finalSo.exists()) {
                                    //noinspection ResultOfMethodCallIgnored
                                    finalSo.delete();
                                }
                                if (!tmpSo.renameTo(finalSo)) {
                                    throw new IOException("Failed saving driver library " + baseName);
                                }
                                //noinspection ResultOfMethodCallIgnored
                                finalSo.setReadable(true, false);
                                //noinspection ResultOfMethodCallIgnored
                                finalSo.setExecutable(true, false);
                                extractedArm64Sos.add(finalSo);
                            } else {
                                //noinspection ResultOfMethodCallIgnored
                                tmpSo.delete();
                                skippedNonArm64++;
                            }
                        }
                        zis.closeEntry();
                    }
                }
            }

            if (extractedArm64Sos.isEmpty()) {
                if (skippedNonArm64 > 0) {
                    throw new IOException("ZIP contains only non-ARM64 .so files (arm64-v8a required)");
                }
                throw new IOException("No valid arm64-v8a Vulkan driver (.so) found inside " + zipDisplayName);
            }

            String metaName = "";
            String metaVersion = "";
            String metaAuthor = "";
            String metaDesc = "";
            String metaLib = "";

            if (metaJsonText != null && !metaJsonText.trim().isEmpty()) {
                try {
                    JSONObject meta = new JSONObject(metaJsonText);
                    metaName    = meta.optString("name", "").trim();
                    metaVersion = meta.optString("driverVersion", "").trim();
                    metaAuthor  = meta.optString("author", "").trim();
                    metaDesc    = meta.optString("description", "").trim();
                    metaLib     = extractBaseName(meta.optString("libraryName", "").trim());
                } catch (JSONException ignored) {
                    /* Malformed meta.json is non-fatal; fall back to detected .so + zip filename */
                }
            }

            File chosenSo = chooseDriverSo(extractedArm64Sos, metaLib);
            if (chosenSo == null) {
                throw new IOException("Could not determine main Vulkan .so inside " + zipDisplayName);
            }

            String displayName = !metaName.isEmpty() ? metaName : stripZipExtension(zipDisplayName);
            if (displayName.isEmpty()) {
                displayName = chosenSo.getName();
            }

            File finalDir = new File(root, id);
            if (!stagingDir.renameTo(finalDir)) {
                throw new IOException("Failed finalizing extracted driver folder");
            }
            //noinspection ResultOfMethodCallIgnored
            finalDir.setReadable(true, false);
            //noinspection ResultOfMethodCallIgnored
            finalDir.setExecutable(true, false);

            DriverEntry entry = new DriverEntry(
                    id,
                    NativeEngineBridge.VK_DRIVER_CUSTOM,
                    displayName,
                    metaVersion,
                    metaAuthor,
                    metaDesc,
                    chosenSo.getName(),
                    finalDir.getAbsolutePath(),
                    zipDisplayName,
                    now);

            List<DriverEntry> existing = readCustomManifest(context);
            existing.add(entry);
            writeCustomManifest(context, existing);
            success = true;
            return entry;
        } finally {
            if (!success && stagingDir.exists()) {
                deleteRecursive(stagingDir);
            }
        }
    }

    /** Deletes an imported custom driver and its isolated Mesa shader cache. */
    public static synchronized boolean removeCustomDriver(Context context, String id) {
        if (id == null || ID_BUNDLED_TURNIP.equals(id) || ID_SYSTEM.equals(id)) {
            return false;
        }
        List<DriverEntry> existing = readCustomManifest(context);
        List<DriverEntry> kept = new ArrayList<>();
        DriverEntry removed = null;
        for (DriverEntry e : existing) {
            if (id.equals(e.id)) {
                removed = e;
            } else {
                kept.add(e);
            }
        }
        if (removed == null) {
            return false;
        }
        writeCustomManifest(context, kept);
        if (!removed.driverDir.isEmpty()) {
            deleteRecursive(new File(removed.driverDir));
        }
        File mesaCache = new File(new File(context.getFilesDir(), "dxvk_cache"), "mesa_cache_" + id);
        if (mesaCache.exists()) {
            deleteRecursive(mesaCache);
        }
        return true;
    }

    private static File chooseDriverSo(List<File> sos, String metaLib) {
        if (!metaLib.isEmpty()) {
            for (File f : sos) {
                if (f.getName().equals(metaLib)) return f;
            }
            for (File f : sos) {
                if (f.getName().equalsIgnoreCase(metaLib)) return f;
            }
        }
        if (sos.size() == 1) {
            return sos.get(0);
        }
        File best = null;
        int bestScore = -1;
        for (File f : sos) {
            String n = f.getName().toLowerCase(Locale.US);
            int score = 0;
            if (n.contains("vulkan")) score += 4;
            if (n.contains("turnip") || n.contains("freedreno")) score += 3;
            if (n.startsWith("vulkan.")) score += 2;
            if (n.contains("adreno") || n.contains("ad0")) score += 1;
            if (best == null || score > bestScore
                    || (score == bestScore && f.length() > best.length())) {
                best = f;
                bestScore = score;
            }
        }
        return best;
    }

    /** Checks ELF64 + AArch64 (EM_AARCH64 = 183) header on extracted .so file. */
    private static boolean isArm64Elf(File file) {
        if (!file.isFile() || file.length() < 64L) return false;
        byte[] hdr = new byte[20];
        try (FileInputStream fis = new FileInputStream(file)) {
            if (readFully(fis, hdr, 20) < 20) return false;
        } catch (IOException e) {
            return false;
        }
        if (hdr[0] != 0x7F || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') return false;
        if (hdr[4] != 2) return false; /* ELFCLASS64 */
        if (hdr[5] != 1) return false; /* ELFDATA2LSB */
        int eMachine = (hdr[18] & 0xFF) | ((hdr[19] & 0xFF) << 8);
        return eMachine == 183; /* EM_AARCH64 */
    }

    private static int readFully(InputStream in, byte[] dst, int len) throws IOException {
        int total = 0;
        while (total < len) {
            int n = in.read(dst, total, len - total);
            if (n < 0) break;
            total += n;
        }
        return total;
    }

    private static String extractBaseName(String entryPath) {
        if (entryPath == null) return "";
        String norm = entryPath.replace('\\', '/');
        int idx = norm.lastIndexOf('/');
        return (idx >= 0) ? norm.substring(idx + 1) : norm;
    }

    private static String sanitizeFileName(String name) {
        return name.replaceAll("[^A-Za-z0-9._+-]", "_");
    }

    private static String stripZipExtension(String fileName) {
        if (fileName == null) return "";
        String s = fileName.trim();
        if (s.toLowerCase(Locale.US).endsWith(".zip")) {
            s = s.substring(0, s.length() - 4);
        } else if (s.toLowerCase(Locale.US).endsWith(".adpkg")) {
            s = s.substring(0, s.length() - 6);
        }
        return s.trim();
    }

    private static String queryDisplayName(Context context, Uri uri) {
        try (Cursor cursor = context.getContentResolver().query(
                uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) {
                    String name = cursor.getString(idx);
                    if (name != null && !name.trim().isEmpty()) {
                        return name.trim();
                    }
                }
            }
        } catch (Exception ignored) {
            /* Fall through to URI path */
        }
        String last = uri.getLastPathSegment();
        if (last != null) {
            int slash = last.lastIndexOf('/');
            if (slash >= 0) last = last.substring(slash + 1);
            int colon = last.lastIndexOf(':');
            if (colon >= 0) last = last.substring(colon + 1);
            if (!last.trim().isEmpty()) return last.trim();
        }
        return "custom_driver.zip";
    }

    private static List<DriverEntry> readCustomManifest(Context context) {
        List<DriverEntry> list = new ArrayList<>();
        File mf = new File(getDriversRoot(context), MANIFEST_FILE);
        if (!mf.isFile()) return list;
        try (FileInputStream fis = new FileInputStream(mf)) {
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = fis.read(buf)) > 0) {
                baos.write(buf, 0, n);
            }
            JSONObject root = new JSONObject(new String(baos.toByteArray(), StandardCharsets.UTF_8));
            JSONArray arr = root.optJSONArray("drivers");
            if (arr == null) return list;
            for (int i = 0; i < arr.length(); ++i) {
                JSONObject obj = arr.optJSONObject(i);
                if (obj == null) continue;
                String id = obj.optString("id", "");
                String lib = obj.optString("libraryName", "");
                String dir = obj.optString("driverDir", "");
                if (id.isEmpty() || lib.isEmpty() || dir.isEmpty()) continue;
                list.add(new DriverEntry(
                        id,
                        NativeEngineBridge.VK_DRIVER_CUSTOM,
                        obj.optString("name", lib),
                        obj.optString("driverVersion", ""),
                        obj.optString("author", ""),
                        obj.optString("description", ""),
                        lib,
                        dir,
                        obj.optString("zipFileName", ""),
                        obj.optLong("addedAt", 0L)));
            }
        } catch (Exception ignored) {
            /* Return whatever parsed cleanly */
        }
        return list;
    }

    private static void writeCustomManifest(Context context, List<DriverEntry> entries) {
        File root = getDriversRoot(context);
        File tmp = new File(root, MANIFEST_FILE + ".tmp");
        File dst = new File(root, MANIFEST_FILE);
        try {
            JSONArray arr = new JSONArray();
            for (DriverEntry e : entries) {
                if (!e.isCustom()) continue;
                JSONObject obj = new JSONObject();
                obj.put("id", e.id);
                obj.put("name", e.name);
                obj.put("driverVersion", e.driverVersion);
                obj.put("author", e.author);
                obj.put("description", e.description);
                obj.put("libraryName", e.libraryName);
                obj.put("driverDir", e.driverDir);
                obj.put("zipFileName", e.zipFileName);
                obj.put("addedAt", e.addedAt);
                arr.put(obj);
            }
            JSONObject doc = new JSONObject();
            doc.put("drivers", arr);
            byte[] bytes = doc.toString(2).getBytes(StandardCharsets.UTF_8);
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(bytes);
                fos.getFD().sync();
            }
            if (dst.exists()) {
                //noinspection ResultOfMethodCallIgnored
                dst.delete();
            }
            //noinspection ResultOfMethodCallIgnored
            tmp.renameTo(dst);
        } catch (Exception ignored) {
            if (tmp.exists()) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
        }
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (File c : children) {
                    deleteRecursive(c);
                }
            }
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}

package org.dmcrecomp.port;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Calendar;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * Manages export (.zip) and import (.zip or raw PC/Steam save files) for DmC save data.
 *
 * Because ISteamRemoteStorage in shims/steam_api_hle.c resolves "SaveData/<name>" relative
 * to the virtual Win32 CWD (Binaries/Win32), live saves live inside app-private storage at:
 *   <filesDir>/UserData/Binaries/Win32/SaveData/
 *
 * Typical files (identical to PC Steam userdata/<id>/220440/remote/):
 *   DMC5_SAVE_00_PROFILE, DMC5_SAVE_00_CHECKPNT, DMC5_SAVE_00_INFO
 *   DMC5_SAVE_DLC_00_PROFILE, DMC5_SAVE_DLC_00_CHECKPNT, DMC5_SAVE_DLC_00_INFO
 */
public final class SaveDataManager {

    public static final String RELATIVE_SAVE_PATH = "UserData/Binaries/Win32/SaveData";
    private static final String BACKUP_REL_PATH   = "UserData/Binaries/Win32/.SaveData_backup";
    private static final String STAGE_PREFIX      = "UserData/Binaries/Win32/.SaveData_stage_";

    private static final int  MAX_ZIP_ENTRIES       = 64;
    private static final long MAX_SINGLE_FILE_BYTES = 16L * 1024L * 1024L;
    private static final long MAX_TOTAL_BYTES       = 32L * 1024L * 1024L;

    private static final Set<String> IGNORED_ZIP_EXTENSIONS = new HashSet<>(Arrays.asList(
            ".txt", ".md", ".url", ".lnk", ".ini", ".log", ".cfg", ".json",
            ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp", ".pdf",
            ".html", ".htm", ".xml", ".nfo", ".ds_store"
    ));

    private static final Set<String> REJECTED_EXTENSIONS = new HashSet<>(Arrays.asList(
            ".so", ".apk", ".exe", ".dll", ".upk", ".tfc", ".bik", ".ogg",
            ".mp4", ".mp3", ".wav", ".flac", ".avi", ".mkv", ".jar", ".dex"
    ));

    public static final class SaveSummary {
        public final int     fileCount;
        public final long    totalBytes;
        public final boolean hasStory;
        public final boolean hasVergil;

        public SaveSummary(int fileCount, long totalBytes, boolean hasStory, boolean hasVergil) {
            this.fileCount  = fileCount;
            this.totalBytes = totalBytes;
            this.hasStory   = hasStory;
            this.hasVergil  = hasVergil;
        }

        public String formatStatusText() {
            if (fileCount <= 0) {
                return "No save files found yet.\nLocation: app data / " + RELATIVE_SAVE_PATH;
            }
            StringBuilder sb = new StringBuilder();
            sb.append(fileCount)
              .append(fileCount == 1 ? " save file (" : " save files (")
              .append(formatBytes(totalBytes))
              .append(")");
            if (hasStory && hasVergil) {
                sb.append(" • Dante Story + Vergil's Downfall");
            } else if (hasStory) {
                sb.append(" • Dante Story");
            } else if (hasVergil) {
                sb.append(" • Vergil's Downfall");
            }
            sb.append("\nLocation: app data / ").append(RELATIVE_SAVE_PATH);
            return sb.toString();
        }
    }

    public static final class TransferResult {
        public final int          fileCount;
        public final long         totalBytes;
        public final List<String> fileNames;

        public TransferResult(int fileCount, long totalBytes, List<String> fileNames) {
            this.fileCount  = fileCount;
            this.totalBytes = totalBytes;
            this.fileNames  = Collections.unmodifiableList(new ArrayList<>(fileNames));
        }
    }

    private SaveDataManager() {}

    public static File getSaveDir(Context context) {
        return new File(context.getFilesDir(), RELATIVE_SAVE_PATH);
    }

    public static String defaultExportZipName() {
        Calendar cal = Calendar.getInstance();
        return String.format(Locale.US, "DmC_Saves_%04d%02d%02d.zip",
                cal.get(Calendar.YEAR),
                cal.get(Calendar.MONTH) + 1,
                cal.get(Calendar.DAY_OF_MONTH));
    }

    /** Inspects the current save directory and summarizes present save slots. */
    public static synchronized SaveSummary inspectSaves(Context context) {
        List<File> files = listSaveFiles(getSaveDir(context));
        long total = 0L;
        boolean hasStory = false;
        boolean hasVergil = false;
        for (File f : files) {
            total += f.length();
            String up = f.getName().toUpperCase(Locale.US);
            if (up.startsWith("DMC5_SAVE_DLC")) {
                hasVergil = true;
            } else if (up.startsWith("DMC5_SAVE_")) {
                hasStory = true;
            }
        }
        return new SaveSummary(files.size(), total, hasStory, hasVergil);
    }

    /** Exports all save files in SaveData/ into a flat PC-compatible .zip archive. */
    public static synchronized TransferResult exportToZipUri(Context context, Uri outUri) throws IOException {
        if (outUri == null) {
            throw new IOException("No export destination selected");
        }
        List<File> files = listSaveFiles(getSaveDir(context));
        if (files.isEmpty()) {
            throw new IOException("No save files found to export");
        }

        OutputStream rawOut = openTruncatingOutputStream(context.getContentResolver(), outUri);
        if (rawOut == null) {
            throw new IOException("Unable to open destination file for writing");
        }

        List<String> exportedNames = new ArrayList<>(files.size());
        long totalBytes = 0L;
        byte[] buf = new byte[32768];

        try (ZipOutputStream zos = new ZipOutputStream(rawOut)) {
            for (File f : files) {
                ZipEntry entry = new ZipEntry(f.getName());
                entry.setTime(f.lastModified());
                zos.putNextEntry(entry);
                try (FileInputStream fis = new FileInputStream(f)) {
                    int n;
                    while ((n = fis.read(buf)) > 0) {
                        zos.write(buf, 0, n);
                        totalBytes += n;
                    }
                }
                zos.closeEntry();
                exportedNames.add(f.getName());
            }
            zos.finish();
        }

        return new TransferResult(exportedNames.size(), totalBytes, exportedNames);
    }

    /**
     * Imports one or more SAF document URIs — each may be either a .zip backup archive
     * (containing DmC save files at root or inside subfolders like SaveData/ or remote/)
     * or raw PC/Steam save files (e.g. DMC5_SAVE_00_PROFILE, DMC5_SAVE_00_CHECKPNT, etc.).
     *
     * Validates and stages everything first, backs up any existing saves being replaced,
     * and then moves staged files into <filesDir>/UserData/Binaries/Win32/SaveData/.
     */
    public static synchronized TransferResult importFromUris(Context context, List<Uri> uris) throws IOException {
        if (uris == null || uris.isEmpty()) {
            throw new IOException("No save files selected");
        }

        File stageDir = new File(context.getFilesDir(), STAGE_PREFIX + System.currentTimeMillis());
        if (stageDir.exists()) {
            deleteRecursive(stageDir);
        }
        if (!stageDir.mkdirs()) {
            throw new IOException("Failed creating temporary staging directory");
        }

        Map<String, File> stagedFiles = new LinkedHashMap<>();
        long[] totalBytesRef = new long[] { 0L };
        boolean sawDriverArtifact = false;

        try {
            ContentResolver cr = context.getContentResolver();
            for (Uri uri : uris) {
                if (uri == null) continue;
                String displayName = queryDisplayName(context, uri);
                InputStream rawIn = cr.openInputStream(uri);
                if (rawIn == null) {
                    throw new IOException("Unable to open selected file: " + displayName);
                }

                try (BufferedInputStream bin = new BufferedInputStream(rawIn, 65536)) {
                    bin.mark(4);
                    byte[] magic = new byte[4];
                    int magicLen = readFully(bin, magic, 4);
                    bin.reset();

                    boolean isZip = magicLen >= 4
                            && magic[0] == 'P' && magic[1] == 'K'
                            && ((magic[2] == 3 && magic[3] == 4) || (magic[2] == 5 && magic[3] == 6));

                    if (isZip) {
                        boolean sawDrv = extractSaveZip(bin, displayName, stageDir, stagedFiles, totalBytesRef);
                        if (sawDrv) sawDriverArtifact = true;
                    } else {
                        extractRawSaveFile(bin, displayName, stageDir, stagedFiles, totalBytesRef);
                    }
                }
            }

            if (stagedFiles.isEmpty()) {
                if (sawDriverArtifact) {
                    throw new IOException("Selected .zip looks like a Vulkan driver package, not DmC save data");
                }
                throw new IOException("No valid DmC save files found in selection");
            }

            File saveDir = getSaveDir(context);
            if (!saveDir.exists() && !saveDir.mkdirs()) {
                throw new IOException("Failed creating SaveData directory");
            }

            /* Back up any existing save files before overwriting so progress is never lost. */
            List<File> existing = listSaveFiles(saveDir);
            if (!existing.isEmpty()) {
                backupExistingSaves(context, existing);
            }

            List<String> importedNames = new ArrayList<>(stagedFiles.size());
            long writtenBytes = 0L;
            for (Map.Entry<String, File> e : stagedFiles.entrySet()) {
                String canonicalName = e.getKey();
                File src = e.getValue();
                removeCaseInsensitiveMatches(saveDir, canonicalName);
                File dst = new File(saveDir, canonicalName);
                moveOrCopyFile(src, dst);
                writtenBytes += dst.length();
                importedNames.add(canonicalName);
            }

            Collections.sort(importedNames);
            return new TransferResult(importedNames.size(), writtenBytes, importedNames);
        } finally {
            deleteRecursive(stageDir);
        }
    }

    private static boolean extractSaveZip(InputStream in,
                                          String zipName,
                                          File stageDir,
                                          Map<String, File> stagedFiles,
                                          long[] totalBytesRef) throws IOException {
        int entryCount = 0;
        boolean sawDriverArtifact = false;
        byte[] buf = new byte[32768];

        try (ZipInputStream zis = new ZipInputStream(in)) {
            ZipEntry ze;
            while ((ze = zis.getNextEntry()) != null) {
                if (++entryCount > MAX_ZIP_ENTRIES) {
                    throw new IOException("Save .zip has too many entries (" + zipName + ")");
                }
                if (ze.isDirectory()) {
                    zis.closeEntry();
                    continue;
                }
                String rawPath = ze.getName();
                if (rawPath == null || rawPath.isEmpty() || rawPath.contains("..")
                        || rawPath.startsWith("__MACOSX/") || rawPath.contains("/__MACOSX/")) {
                    zis.closeEntry();
                    continue;
                }
                String baseName = extractBaseName(rawPath);
                if (baseName.isEmpty() || baseName.startsWith(".")) {
                    zis.closeEntry();
                    continue;
                }
                String lower = baseName.toLowerCase(Locale.US);
                if ("meta.json".equals(lower) || lower.endsWith(".so")) {
                    sawDriverArtifact = true;
                    zis.closeEntry();
                    continue;
                }
                if (hasExtensionIn(lower, IGNORED_ZIP_EXTENSIONS) || hasExtensionIn(lower, REJECTED_EXTENSIONS)) {
                    zis.closeEntry();
                    continue;
                }

                String canonical = canonicalizeSaveName(baseName);
                if (canonical.isEmpty()) {
                    zis.closeEntry();
                    continue;
                }

                File outFile = new File(stageDir, canonical);
                long entryBytes = 0L;
                try (FileOutputStream fos = new FileOutputStream(outFile)) {
                    int n;
                    while ((n = zis.read(buf)) > 0) {
                        entryBytes += n;
                        totalBytesRef[0] += n;
                        if (entryBytes > MAX_SINGLE_FILE_BYTES) {
                            throw new IOException("Save file exceeds 16 MB limit: " + canonical);
                        }
                        if (totalBytesRef[0] > MAX_TOTAL_BYTES) {
                            throw new IOException("Total imported save size exceeds 32 MB limit");
                        }
                        fos.write(buf, 0, n);
                    }
                }
                if (entryBytes <= 0L) {
                    //noinspection ResultOfMethodCallIgnored
                    outFile.delete();
                } else {
                    stagedFiles.put(canonical, outFile);
                }
                zis.closeEntry();
            }
        }
        return sawDriverArtifact;
    }

    private static void extractRawSaveFile(InputStream in,
                                           String displayName,
                                           File stageDir,
                                           Map<String, File> stagedFiles,
                                           long[] totalBytesRef) throws IOException {
        String baseName = extractBaseName(displayName);
        if (baseName.isEmpty() || baseName.startsWith(".")) {
            throw new IOException("Invalid save filename: " + displayName);
        }
        String lower = baseName.toLowerCase(Locale.US);
        if (hasExtensionIn(lower, REJECTED_EXTENSIONS) || hasExtensionIn(lower, IGNORED_ZIP_EXTENSIONS)) {
            throw new IOException("Unsupported file type for save data: " + baseName);
        }
        String canonical = canonicalizeSaveName(baseName);
        if (canonical.isEmpty()) {
            throw new IOException("Invalid save filename: " + displayName);
        }

        File outFile = new File(stageDir, canonical);
        long fileBytes = 0L;
        byte[] buf = new byte[32768];
        try (FileOutputStream fos = new FileOutputStream(outFile)) {
            int n;
            while ((n = in.read(buf)) > 0) {
                fileBytes += n;
                totalBytesRef[0] += n;
                if (fileBytes > MAX_SINGLE_FILE_BYTES) {
                    throw new IOException("Save file exceeds 16 MB limit: " + canonical);
                }
                if (totalBytesRef[0] > MAX_TOTAL_BYTES) {
                    throw new IOException("Total imported save size exceeds 32 MB limit");
                }
                fos.write(buf, 0, n);
            }
        }
        if (fileBytes <= 0L) {
            //noinspection ResultOfMethodCallIgnored
            outFile.delete();
            throw new IOException("Selected save file is empty: " + baseName);
        }
        stagedFiles.put(canonical, outFile);
    }

    private static void backupExistingSaves(Context context, List<File> existing) {
        File backupDir = new File(context.getFilesDir(), BACKUP_REL_PATH);
        if (backupDir.exists()) {
            deleteRecursive(backupDir);
        }
        if (!backupDir.mkdirs()) {
            return;
        }
        byte[] buf = new byte[32768];
        for (File f : existing) {
            File dst = new File(backupDir, f.getName());
            try (FileInputStream fis = new FileInputStream(f);
                 FileOutputStream fos = new FileOutputStream(dst)) {
                int n;
                while ((n = fis.read(buf)) > 0) {
                    fos.write(buf, 0, n);
                }
            } catch (IOException ignored) {
                /* Best-effort backup */
            }
        }
    }

    private static List<File> listSaveFiles(File dir) {
        List<File> out = new ArrayList<>();
        if (dir == null || !dir.isDirectory()) {
            return out;
        }
        File[] children = dir.listFiles();
        if (children == null) {
            return out;
        }
        for (File f : children) {
            if (f.isFile() && !f.getName().startsWith(".") && f.length() > 0L) {
                out.add(f);
            }
        }
        Collections.sort(out, Comparator.comparing(File::getName));
        return out;
    }

    private static void removeCaseInsensitiveMatches(File dir, String targetName) {
        File[] children = dir.listFiles();
        if (children == null) return;
        for (File f : children) {
            if (f.isFile() && f.getName().equalsIgnoreCase(targetName)) {
                //noinspection ResultOfMethodCallIgnored
                f.delete();
            }
        }
    }

    private static void moveOrCopyFile(File src, File dst) throws IOException {
        if (dst.exists()) {
            //noinspection ResultOfMethodCallIgnored
            dst.delete();
        }
        if (src.renameTo(dst)) {
            return;
        }
        byte[] buf = new byte[32768];
        try (FileInputStream fis = new FileInputStream(src);
             FileOutputStream fos = new FileOutputStream(dst)) {
            int n;
            while ((n = fis.read(buf)) > 0) {
                fos.write(buf, 0, n);
            }
        }
        //noinspection ResultOfMethodCallIgnored
        src.delete();
    }

    private static OutputStream openTruncatingOutputStream(ContentResolver cr, Uri uri) throws IOException {
        try {
            return cr.openOutputStream(uri, "wt");
        } catch (IllegalArgumentException | UnsupportedOperationException e) {
            return cr.openOutputStream(uri);
        }
    }

    private static boolean hasExtensionIn(String lowerName, Set<String> exts) {
        for (String ext : exts) {
            if (lowerName.endsWith(ext)) {
                return true;
            }
        }
        return false;
    }

    private static String extractBaseName(String rawPath) {
        if (rawPath == null) return "";
        String norm = rawPath.replace('\\', '/');
        int slash = norm.lastIndexOf('/');
        return (slash >= 0) ? norm.substring(slash + 1) : norm;
    }

    private static String canonicalizeSaveName(String name) {
        StringBuilder sb = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); ++i) {
            char ch = name.charAt(i);
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                    || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.') {
                sb.append(ch);
            }
        }
        String clean = sb.toString();
        while (clean.startsWith(".")) {
            clean = clean.substring(1);
        }
        if (clean.length() > 128) {
            clean = clean.substring(0, 128);
        }
        /* Match DmC's exact uppercase ISteamRemoteStorage names on case-sensitive Android FS. */
        if (clean.toUpperCase(Locale.US).startsWith("DMC5_SAVE")) {
            return clean.toUpperCase(Locale.US);
        }
        return clean;
    }

    private static String queryDisplayName(Context context, Uri uri) {
        String fallback = "save_file";
        try (Cursor c = context.getContentResolver().query(
                uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) {
                    String s = c.getString(idx);
                    if (s != null && !s.trim().isEmpty()) {
                        return s.trim();
                    }
                }
            }
        } catch (Exception ignored) {
        }
        String last = uri.getLastPathSegment();
        if (last != null && !last.trim().isEmpty()) {
            return extractBaseName(last.trim());
        }
        return fallback;
    }

    private static int readFully(InputStream in, byte[] dst, int len) throws IOException {
        int off = 0;
        while (off < len) {
            int n = in.read(dst, off, len - off);
            if (n < 0) break;
            off += n;
        }
        return off;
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

    public static String formatBytes(long bytes) {
        if (bytes < 1024L) {
            return bytes + " B";
        }
        if (bytes < 1024L * 1024L) {
            return String.format(Locale.US, "%.1f KB", bytes / 1024.0);
        }
        return String.format(Locale.US, "%.2f MB", bytes / (1024.0 * 1024.0));
    }
}
